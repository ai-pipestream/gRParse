#include "pdf_form_page_content.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "collectors/collector_support.h"
#include "form_keying_lines.h"
#include "grparse/pdf_backend_trailer.h"
#include "grparse/remote_page_source.h"

namespace grparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace docv1 = ai::pipestream::document::v1;

// Text and paths of the widget pages only, no rasters.
constexpr auto kContentDeadline = std::chrono::seconds(120);

// What one call brought back.
struct Answer {
  std::optional<pdfv1::LoadStatus> load_status;
  std::string load_detail;
  // The contract reads a family missing from the verdicts as unsupported.
  pdfv1::FamilySupport text = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  pdfv1::FamilySupport shapes = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  std::map<uint32_t, std::vector<pdfv1::TextCell>> cells;
  std::map<uint32_t, std::vector<pdfv1::VectorShape>> paths;
  PdfParseTally tally;
  grpc::Status status;
};

Answer ask(pdfv1::PdfBackendService::Stub* stub, const std::string& bytes, bool send_bytes,
           const std::string& sha256, uint32_t begin, uint32_t end,
           std::chrono::system_clock::time_point deadline, const CollectorCancelled& cancelled) {
  Answer answer;
  grpc::ClientContext context;
  // The inbound call's cancel ends this call with it.
  CancelWatch watch(context, cancelled);
  context.set_deadline(deadline);
  pdfv1::ParseRequest request;
  if (!sha256.empty()) request.mutable_document()->set_sha256(sha256);
  if (send_bytes) request.mutable_document()->set_data(bytes);
  request.add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
  request.add_families(pdfv1::PDF_FAMILY_VECTOR_SHAPES);
  request.mutable_pages()->set_begin(begin);
  request.mutable_pages()->set_end(end);
  auto reader = stub->Parse(&context, request);
  pdfv1::ParseResponse message;
  while (reader->Read(&message)) {
    answer.tally.absorb(message);
    if (message.has_header()) {
      const auto& caps = message.header().capabilities();
      answer.load_status = caps.load_status();
      answer.load_detail = caps.load_detail();
      for (const auto& verdict : caps.families()) {
        if (verdict.family() == pdfv1::PDF_FAMILY_TEXT_CELLS) answer.text = verdict.support();
        if (verdict.family() == pdfv1::PDF_FAMILY_VECTOR_SHAPES) {
          answer.shapes = verdict.support();
        }
      }
    } else if (message.has_page()) {
      const uint32_t index = message.page().page_index();
      for (const auto& cell : message.page().text_cells()) answer.cells[index].push_back(cell);
      for (const auto& shape : message.page().shapes()) answer.paths[index].push_back(shape);
    }
  }
  answer.status = reader->Finish();
  return answer;
}

// What a page's words lack that the keying reads, said for a warning; empty
// when nothing is missing or there are no words. Without the backend's
// lines, words are joined by the space between their boxes; without the
// baseline and the font's measures (has_font_measures, the test the
// keying measures a word by), each word is measured by its own box. Both
// read most labels alike, but not all of them. The page is judged by
// whether the backend sent these at all: a backend that reads them leaves
// a word without them where it cannot read them (a glyph it cannot
// measure, a font whose capitals stand outside its ascent), which the
// keying handles word by word and is no gap in the page.
std::string unmeasured(const std::vector<pdfv1::TextCell>& cells, const std::string& name) {
  if (cells.empty()) return {};
  const bool lines = std::ranges::any_of(cells, [](const auto& cell) { return cell.has_line(); });
  const bool measures = std::ranges::any_of(cells, pdf_form::has_font_measures);
  if (lines && measures) return {};
  std::string what = !lines && !measures ? "printed lines or font measures"
                     : !lines            ? "printed lines"
                                         : "font measures";
  return name + " sent the page's words without " + what +
         "; the keying formed them from the words' boxes, which names some fields differently";
}

void leave_gap(const std::string& reason, std::vector<PdfPageWidgets>* pages) {
  for (PdfPageWidgets& page : *pages) page.content_gap = reason;
}

}  // namespace

void fetch_pdf_form_page_content(const std::string& bytes, const std::string& target,
                                 std::chrono::system_clock::time_point deadline,
                                 const std::string& sha256, const CollectorCancelled& cancelled,
                                 const std::string& engine, std::vector<PdfPageWidgets>* pages,
                                 std::vector<Warning>* warnings) {
  if (pages == nullptr || pages->empty()) return;
  try {
    // One call per run of consecutive widget pages, so the pages between
    // two runs are neither streamed nor held.
    std::set<uint32_t> wanted;
    for (const PdfPageWidgets& page : *pages) {
      if (page.page_number > 0) wanted.insert(static_cast<uint32_t>(page.page_number - 1));
    }
    if (wanted.empty()) return;
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (const uint32_t index : wanted) {
      if (!runs.empty() && runs.back().second == index) {
        runs.back().second = index + 1;
      } else {
        runs.emplace_back(index, index + 1);
      }
    }
    auto stub = pdfv1::PdfBackendService::NewStub(pdf_backend_channel(target));
    const auto budget =
        std::min(deadline, std::chrono::system_clock::now() + kContentDeadline);
    Answer answer;
    // Each call's account, with its page when the call was for one page.
    std::vector<std::pair<PdfParseTally, std::optional<int32_t>>> tallies;
    for (const auto& [begin, end] : runs) {
      Answer run = ask(stub.get(), bytes, sha256.empty(), sha256, begin, end, budget, cancelled);
      if (run.status.ok() && run.load_status == pdfv1::LOAD_STATUS_BYTES_REQUIRED &&
          !sha256.empty()) {
        run = ask(stub.get(), bytes, true, sha256, begin, end, budget, cancelled);
      }
      if (!run.status.ok()) {
        std::string reason = target + ": " + run.status.error_message();
        const bool timed_out = run.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED;
        if (timed_out) {
          reason += "; " +
                    time_limit_name(deadline, budget,
                                    "the " + std::to_string(kContentDeadline.count()) +
                                        " s form page text limit") +
                    " ran out";
        }
        leave_gap(reason, pages);
        for (PdfPageWidgets& page : *pages) page.content_timed_out = timed_out;
        return;
      }
      if (run.load_status != pdfv1::LOAD_STATUS_OK) {
        leave_gap(target + ": " +
                      pdfv1::LoadStatus_Name(
                          run.load_status.value_or(pdfv1::LOAD_STATUS_UNSPECIFIED)) +
                      (run.load_detail.empty() ? "" : " (" + run.load_detail + ")"),
                  pages);
        return;
      }
      // A family one call lacks the backend lacks.
      if (tallies.empty() || run.text == pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND) {
        answer.text = run.text;
      }
      if (tallies.empty() || run.shapes == pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND) {
        answer.shapes = run.shapes;
      }
      for (auto& [index, cells] : run.cells) {
        if (wanted.contains(index)) answer.cells[index] = std::move(cells);
      }
      for (auto& [index, paths] : run.paths) {
        if (wanted.contains(index)) answer.paths[index] = std::move(paths);
      }
      const std::optional<int32_t> one_page =
          end == begin + 1 ? std::optional<int32_t>(static_cast<int32_t>(end)) : std::nullopt;
      tallies.emplace_back(std::move(run.tally), one_page);
    }
    // A document without a text layer, or without a painted path, was read:
    // the family is absent from it, not from the backend.
    const bool text = answer.text != pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
    const bool shapes = answer.shapes != pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
    const std::string name = engine.empty() ? target : engine;
    std::string gap;
    if (!text) gap = name + " does not read text cells";
    if (!shapes) {
      gap += (gap.empty() ? name + " does not read" : " or") + std::string(" vector shapes");
    }
    for (PdfPageWidgets& page : *pages) {
      if (page.page_number <= 0) continue;
      const auto index = static_cast<uint32_t>(page.page_number - 1);
      page.text_cells_read = text;
      page.shapes_read = shapes;
      page.content_gap = gap;
      if (auto found = answer.cells.find(index); found != answer.cells.end()) {
        page.text_cells = std::move(found->second);
      }
      if (warnings != nullptr) {
        if (std::string missing = unmeasured(page.text_cells, name); !missing.empty()) {
          Warning warning(docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE,
                          "form field keying, page " + std::to_string(page.page_number) + ": " +
                              missing);
          warning.page_no = page.page_number;
          warnings->push_back(std::move(warning));
        }
      }
      if (auto found = answer.paths.find(index); found != answer.paths.end()) {
        page.shapes = std::move(found->second);
      }
    }
    if (warnings != nullptr) {
      // A call that covers several pages leaves a total that does not match
      // on no page; what the engine skipped names the page the engine named.
      for (auto& [tally, page] : tallies) {
        for (Warning& warning : tally.warnings(name, page)) {
          warnings->push_back(std::move(warning));
        }
      }
    }
  } catch (const std::exception& error) {
    for (PdfPageWidgets& page : *pages) {
      page.text_cells_read = false;
      page.shapes_read = false;
      page.text_cells.clear();
      page.shapes.clear();
    }
    leave_gap(target + ": " + error.what(), pages);
  }
}

}  // namespace grparse
