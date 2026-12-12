#include "pdf_form_page_content.h"

#include <algorithm>
#include <map>
#include <optional>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "collectors/collector_support.h"
#include "grparse/pdf_backend_trailer.h"
#include "grparse/remote_page_source.h"

namespace grparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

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
    uint32_t begin = 0;
    uint32_t end = 0;
    bool any = false;
    for (const PdfPageWidgets& page : *pages) {
      if (page.page_number <= 0) continue;
      const auto index = static_cast<uint32_t>(page.page_number - 1);
      begin = any ? std::min(begin, index) : index;
      end = any ? std::max(end, index + 1) : index + 1;
      any = true;
    }
    if (!any) return;
    auto stub = pdfv1::PdfBackendService::NewStub(pdf_backend_channel(target));
    const auto budget =
        std::min(deadline, std::chrono::system_clock::now() + kContentDeadline);
    bool send_bytes = sha256.empty();
    Answer answer = ask(stub.get(), bytes, send_bytes, sha256, begin, end, budget, cancelled);
    if (answer.status.ok() && answer.load_status == pdfv1::LOAD_STATUS_BYTES_REQUIRED &&
        !send_bytes) {
      answer = ask(stub.get(), bytes, true, sha256, begin, end, budget, cancelled);
    }
    if (!answer.status.ok()) {
      leave_gap(target + ": " + answer.status.error_message(), pages);
      return;
    }
    if (answer.load_status != pdfv1::LOAD_STATUS_OK) {
      leave_gap(target + ": " +
                    pdfv1::LoadStatus_Name(
                        answer.load_status.value_or(pdfv1::LOAD_STATUS_UNSPECIFIED)) +
                    (answer.load_detail.empty() ? "" : " (" + answer.load_detail + ")"),
                pages);
      return;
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
      if (auto found = answer.paths.find(index); found != answer.paths.end()) {
        page.shapes = std::move(found->second);
      }
    }
    if (warnings != nullptr) {
      // The call covers a page range, so a total that does not match names
      // no page; what the engine skipped names the page the engine named.
      for (Warning& warning : answer.tally.warnings(name, std::nullopt)) {
        warnings->push_back(std::move(warning));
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
