// The second call the geometric keying makes to the backend that sent a
// PDF's widgets (pdf_form_page_content.h): the text cells and painted paths
// of the pages that have widgets. An in-process backend answers both calls,
// so the request (families, page range, handshake), the verdicts and a
// failed call are covered on the wire, and the whole step
// (fold_pdf_form_widgets_from_backend) runs once for each keying.

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/pdf_form_page_content.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/pdf_form_widgets.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr const char* kBytes = "%PDF-fake";

// A four-page document with one widget on page 2 and the label printed
// beside it. Serves the form-field call and the page content call.
class ContentBackend final : public pdfv1::PdfBackendService::Service {
 public:
  pdfv1::FamilySupport text = pdfv1::FAMILY_SUPPORT_SUPPORTED;
  pdfv1::FamilySupport shapes = pdfv1::FAMILY_SUPPORT_SUPPORTED;
  // The backend knows the document only once a call carried its bytes.
  bool cache_required = false;
  // Set, the content call ends in content_code with this message after the
  // header.
  std::string content_failure;
  grpc::StatusCode content_code = grpc::StatusCode::INTERNAL;
  // Off, the words come without their printed lines and font measures.
  bool measured = true;
  // Set, the words come without the font's capital height only.
  bool without_cap_height = false;
  // The verdict on vector shapes of a call that starts at page 4, when it
  // differs from the first call's.
  std::optional<pdfv1::FamilySupport> later_shapes;
  // Set, each content call closes with a trailer that counts one text cell
  // more than it sent.
  bool overcount = false;

  std::vector<pdfv1::ParseRequest> content_requests;

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest* request,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    const bool forms = request->families_size() == 1 &&
                       request->families(0) == pdfv1::PDF_FAMILY_FORM_FIELDS;
    if (!forms) content_requests.push_back(*request);
    pdfv1::ParseResponse header;
    auto* caps = header.mutable_header()->mutable_capabilities();
    caps->set_backend_name("fake-forms");
    if (cache_required && !cached_ && request->document().data().empty()) {
      caps->set_load_status(pdfv1::LOAD_STATUS_BYTES_REQUIRED);
      writer->Write(header);
      return grpc::Status::OK;
    }
    if (!request->document().data().empty()) cached_ = true;
    caps->set_load_status(pdfv1::LOAD_STATUS_OK);
    caps->set_page_count(4);
    const auto verdict = [caps](pdfv1::PdfFamily family, pdfv1::FamilySupport support) {
      auto* added = caps->add_families();
      added->set_family(family);
      added->set_support(support);
    };
    if (forms) {
      verdict(pdfv1::PDF_FAMILY_FORM_FIELDS, pdfv1::FAMILY_SUPPORT_SUPPORTED);
    } else {
      const bool later = request->has_pages() && request->pages().begin() >= 3;
      verdict(pdfv1::PDF_FAMILY_TEXT_CELLS, text);
      verdict(pdfv1::PDF_FAMILY_VECTOR_SHAPES,
              later && later_shapes.has_value() ? *later_shapes : shapes);
    }
    for (uint32_t index = 0; index < 4; ++index) {
      auto* info = header.mutable_header()->add_pages();
      info->set_page_index(index);
      info->set_width_pts(FormPage::kWidth);
      info->set_height_pts(FormPage::kHeight);
    }
    writer->Write(header);
    if (forms) {
      pdfv1::ParseResponse page;
      page.mutable_page()->set_page_index(1);
      *page.mutable_page()->add_form_fields() = printed().widgets.fields[0];
      writer->Write(page);
      return grpc::Status::OK;
    }
    if (!content_failure.empty()) return grpc::Status(content_code, content_failure);
    const uint32_t begin = request->has_pages() ? request->pages().begin() : 0;
    const uint32_t end = request->has_pages() ? request->pages().end() : 4;
    uint64_t cells = 0;
    for (uint32_t index = begin; index < end; ++index) {
      pdfv1::ParseResponse page;
      page.mutable_page()->set_page_index(index);
      if (index == 1) {
        const FormPage source = printed();
        if (text == pdfv1::FAMILY_SUPPORT_SUPPORTED) {
          for (const auto& cell : source.widgets.text_cells) {
            pdfv1::TextCell* sent = page.mutable_page()->add_text_cells();
            *sent = cell;
            if (!measured) {
              sent->clear_line();
              sent->clear_baseline();
              sent->clear_ascent();
              sent->clear_descent();
              sent->clear_cap_height();
            }
            if (without_cap_height) sent->clear_cap_height();
          }
        }
        if (shapes == pdfv1::FAMILY_SUPPORT_SUPPORTED) {
          for (const auto& shape : source.widgets.shapes) *page.mutable_page()->add_shapes() = shape;
        }
      }
      cells += static_cast<uint64_t>(page.page().text_cells_size());
      writer->Write(page);
    }
    if (overcount) {
      pdfv1::ParseResponse trailer;
      pdfv1::FamilyCount* count = trailer.mutable_trailer()->add_counts();
      count->set_family(pdfv1::PDF_FAMILY_TEXT_CELLS);
      count->set_count(cells + 1);
      writer->Write(trailer);
    }
    return grpc::Status::OK;
  }

  // Page 2 as printed: a label, the widget to its right (tooltip "Legal
  // name"), and a stroked box around the widget.
  static FormPage printed() {
    FormPage page(1.0, 2);
    page.text("Name", {72, 100, 110, 112});
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {160, 97, 400, 115}, "Ada")
        .set_alternate_name("Legal name");
    page.stroked_rectangle({160, 97, 400, 115});
    // As a backend that forms lines sends the word: its line, its baseline
    // 2.5 over the box's bottom and its font's measures.
    pdfv1::TextCell& word = page.widgets.text_cells[0];
    word.set_line(0);
    word.set_baseline(FormPage::kHeight - 112 + 2.5);
    word.set_ascent(9.5);
    word.set_descent(-2.5);
    word.set_cap_height(7);
    return page;
  }

 private:
  bool cached_ = false;
};

struct Served {
  explicit Served(ContentBackend* backend) {
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(backend);
    server = builder.BuildAndStart();
    require(server != nullptr && port != 0, "fake backend started");
    target = "127.0.0.1:" + std::to_string(port);
  }
  std::unique_ptr<grpc::Server> server;
  std::string target;
};

std::chrono::system_clock::time_point soon() {
  return std::chrono::system_clock::now() + std::chrono::seconds(20);
}

// Widgets on pages 2 and 4, as the form-field call would have left them.
std::vector<grparse::PdfPageWidgets> widget_pages() {
  std::vector<grparse::PdfPageWidgets> pages(2);
  pages[0].page_number = 2;
  pages[1].page_number = 4;
  return pages;
}

void verify_the_call_asks_for_the_widget_pages_only() {
  ContentBackend backend;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();
  std::vector<grparse::Warning> warnings;

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, &warnings);

  require_equal(backend.content_requests.size(), size_t{2},
                "one call per run of pages with widgets: page 3 is not asked for");
  for (const pdfv1::ParseRequest& request : backend.content_requests) {
    require(request.families_size() == 2 &&
                request.families(0) == pdfv1::PDF_FAMILY_TEXT_CELLS &&
                request.families(1) == pdfv1::PDF_FAMILY_VECTOR_SHAPES,
            "for text cells and vector shapes, nothing else");
    require_equal(request.document().data(), kBytes, "without a hash the bytes go up front");
  }
  require_equal(backend.content_requests[0].pages().begin(), 1u, "page 2 (zero-based 1)");
  require_equal(backend.content_requests[0].pages().end(), 2u, "alone, the end excluded");
  require_equal(backend.content_requests[1].pages().begin(), 3u, "then page 4");
  require_equal(backend.content_requests[1].pages().end(), 4u, "alone");
  require(warnings.empty(), "a clean answer leaves no warning");

  require(pages[0].text_cells_read && pages[0].shapes_read, "both families were read");
  require(pages[0].content_gap.empty(), "nothing is missing");
  require_equal(pages[0].text_cells.size(), size_t{1}, "page 2's text cell");
  require_equal(pages[0].text_cells[0].text(), "Name", "with its text");
  require_equal(pages[0].shapes.size(), size_t{1}, "page 2's painted path");
  require(pages[1].text_cells_read && pages[1].text_cells.empty() && pages[1].shapes.empty(),
          "page 4 was read and is empty");
}

void verify_words_without_lines_or_measures_are_named() {
  ContentBackend backend;
  backend.measured = false;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();
  std::vector<grparse::Warning> warnings;

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, &warnings);

  require_equal(warnings.size(), size_t{1}, "one warning, for the page with words");
  require(warnings[0].code == docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE &&
              warnings[0].page_no.value_or(0) == 2,
          "an incomplete pass on page 2");
  require_equal(warnings[0].message,
                std::string("form field keying, page 2: fake-forms sent the page's words without "
                            "printed lines or font measures; the keying formed them from the "
                            "words' boxes, which names some fields differently"),
                "naming the backend and what it did not send");
  require(pages[0].text_cells_read && pages[0].text_cells.size() == 1,
          "the words are read all the same");
}

void verify_words_without_a_capital_height_are_named() {
  // The keying measures a word by its baseline and all three of the font's
  // measures; a backend that sends the rest but no capital height is named
  // as well.
  ContentBackend backend;
  backend.without_cap_height = true;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();
  std::vector<grparse::Warning> warnings;

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, &warnings);

  require_equal(warnings.size(), size_t{1}, "one warning, for the page with words");
  require_equal(warnings[0].message,
                std::string("form field keying, page 2: fake-forms sent the page's words without "
                            "font measures; the keying formed them from the words' boxes, which "
                            "names some fields differently"),
                "the lines were sent, the measures were not");
}

void verify_a_count_mismatch_names_the_page_of_a_one_page_call() {
  ContentBackend backend;
  backend.overcount = true;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();
  std::vector<grparse::Warning> warnings;

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, &warnings);

  require_equal(warnings.size(), size_t{2}, "one mismatch per call");
  require(warnings[0].code == docv1::WARNING_CODE_BACKEND_COUNT_MISMATCH &&
              warnings[0].page_no.value_or(0) == 2 && warnings[0].message.contains("for page 2"),
          "the call for page 2 alone names page 2: " + warnings[0].message);
  require(warnings[1].code == docv1::WARNING_CODE_BACKEND_COUNT_MISMATCH &&
              warnings[1].page_no.value_or(0) == 4 && warnings[1].message.contains("for page 4"),
          "the call for page 4 alone names page 4: " + warnings[1].message);

  // Widgets on pages 2 and 3: one call for both, and a total that does not
  // match on no page.
  std::vector<grparse::PdfPageWidgets> run(2);
  run[0].page_number = 2;
  run[1].page_number = 3;
  warnings.clear();
  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms", &run,
                                       &warnings);
  require_equal(warnings.size(), size_t{1}, "one call, one mismatch");
  require(warnings[0].code == docv1::WARNING_CODE_BACKEND_COUNT_MISMATCH &&
              !warnings[0].page_no.has_value() && !warnings[0].message.contains("for page"),
          "on no page: " + warnings[0].message);
}

void verify_a_family_a_later_call_lacks_is_lacking() {
  // The first call reads vector shapes, the call for page 4 says the
  // backend cannot: the backend lacks them, for every page.
  ContentBackend backend;
  backend.later_shapes = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, nullptr);

  require_equal(backend.content_requests.size(), size_t{2}, "two runs, two calls");
  require(!pages[0].shapes_read && !pages[1].shapes_read, "no page counts its shapes as read");
  require_equal(pages[0].content_gap, "fake-forms does not read vector shapes",
                "the gap names the family the later call lacked");
  require(pages[0].text_cells_read && pages[0].text_cells.size() == 1, "the words are read");
}

void verify_the_handshake_sends_the_bytes_once_asked() {
  ContentBackend backend;
  backend.cache_required = true;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "abc123", {}, "fake-forms",
                                       &pages, nullptr);

  require_equal(backend.content_requests.size(), size_t{3},
                "the hash alone, then the bytes, then the hash for the next run");
  require(backend.content_requests[0].document().data().empty() &&
              backend.content_requests[0].document().sha256() == "abc123",
          "the first call carries the hash");
  require_equal(backend.content_requests[1].document().data(), kBytes,
                "the second carries the bytes");
  require(backend.content_requests[2].document().data().empty(),
          "the backend has the document by then");
  require(pages[0].text_cells_read && pages[0].text_cells.size() == 1, "and is answered");
}

void verify_a_family_the_backend_lacks_is_named() {
  ContentBackend backend;
  backend.shapes = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  // A document without a text layer was still read for one.
  backend.text = pdfv1::FAMILY_SUPPORT_ABSENT_IN_DOCUMENT;
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, nullptr);

  require(pages[0].text_cells_read, "text absent from the document counts as read");
  require(!pages[0].shapes_read, "shapes the backend cannot read do not");
  require_equal(pages[0].content_gap, "fake-forms does not read vector shapes",
                "the gap names the backend and the family");

  ContentBackend neither;
  neither.text = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  neither.shapes = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
  const Served second(&neither);
  pages = widget_pages();
  grparse::fetch_pdf_form_page_content(kBytes, second.target, soon(), "", {}, "fake-forms",
                                       &pages, nullptr);
  require(!pages[1].text_cells_read && !pages[1].shapes_read, "neither family read");
  require_equal(pages[1].content_gap, "fake-forms does not read text cells or vector shapes",
                "both are named");
}

void verify_a_failed_call_leaves_the_widgets_and_the_reason() {
  ContentBackend backend;
  backend.content_failure = "engine gave up";
  const Served served(&backend);
  std::vector<grparse::PdfPageWidgets> pages = widget_pages();

  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, nullptr);

  require_equal(pages.size(), size_t{2}, "the widget pages stay");
  require(!pages[0].text_cells_read && !pages[0].shapes_read, "nothing was read");
  require_equal(pages[0].content_gap, served.target + ": engine gave up",
                "the reason names the backend and what it said");

  require(!pages[0].content_timed_out, "a failure is not a timeout");

  // A time limit is told apart from a failure, with the limit that ran out.
  backend.content_code = grpc::StatusCode::DEADLINE_EXCEEDED;
  pages = widget_pages();
  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms",
                                       &pages, nullptr);
  require(pages[0].content_timed_out && pages[1].content_timed_out &&
              pages[0].content_gap.ends_with("the service's own limit ran out"),
          "the gap says which limit ran out: " + pages[0].content_gap);

  std::vector<grparse::PdfPageWidgets> none;
  grparse::fetch_pdf_form_page_content(kBytes, served.target, soon(), "", {}, "fake-forms", &none,
                                       nullptr);
  require_equal(backend.content_requests.size(), size_t{2}, "no widget page, no call");
}

// The document a parse of the fake's PDF would leave: the label on page 2.
docv1::Document parsed() { return ContentBackend::printed().document; }

void verify_the_step_keys_by_the_keying_asked_for() {
  ContentBackend backend;
  const Served served(&backend);
  ::setenv("GRPARSE_PDF_BACKEND", served.target.c_str(), 1);

  docv1::Document by_widget = parsed();
  std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_from_backend(kBytes, soon(), &by_widget);
  require(warnings.empty(), "the widget's own key: no warning");
  require(backend.content_requests.empty(), "and no second call");
  require_equal(outline(by_widget),
                "text \"Name\"\n"
                "field_region\n"
                "  field name=name kind=text value=\"Ada\"\n"
                "    field_key \"Legal name\"\n"
                "    field_value \"Ada\"\n",
                "unset, the key is the tooltip and the printed label stays in the body");

  docv1::Document geometric = parsed();
  warnings = grparse::fold_pdf_form_widgets_from_backend(kBytes, soon(), &geometric, {},
                                                         grparse::PdfFormKeying::kGeometric);
  require(warnings.empty(), "the geometric keying: no warning");
  require_equal(backend.content_requests.size(), size_t{1}, "one call for the page's content");
  require_equal(backend.content_requests[0].pages().begin(), 1u, "for the widget's page");
  require_equal(backend.content_requests[0].pages().end(), 2u, "alone");
  require(!backend.content_requests[0].document().sha256().empty(),
          "under the handshake of the widget call");
  require_equal(outline(geometric),
                "field_region\n"
                "  field name=name kind=text value=\"Ada\"\n"
                "    field_key \"Name\"\n"
                "    field_value \"Ada\"\n",
                "the key is the printed label, which leaves the body");
  require_equal(geometric.field_items(0).description(), "Legal name",
                "the tooltip stays on the field's typed state");

  // The content call fails: the widgets are still folded, keyed from the
  // document's own blocks, and the page says what was missing.
  backend.content_failure = "engine gave up";
  docv1::Document degraded = parsed();
  warnings = grparse::fold_pdf_form_widgets_from_backend(kBytes, soon(), &degraded, {},
                                                         grparse::PdfFormKeying::kGeometric);
  require_equal(warnings.size(), size_t{2}, "one warning for the words, one for the rules");
  for (const grparse::Warning& warning : warnings) {
    require(warning.code == docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE &&
                warning.page_no.value_or(0) == 2,
            "an incomplete pass on the widget's page");
    require(warning.message.contains("engine gave up"), "saying why: " + warning.message);
    require(!warning.ran_out_of_time, "a failure is not flagged as a timeout");
  }
  require(warnings[0].message.contains("words were not read") &&
              warnings[1].message.contains("printed rules were not read"),
          "naming what was not read: " + warnings[0].message + " / " + warnings[1].message);
  require_equal(degraded.field_items_size(), 1, "the widget is folded all the same");

  backend.content_code = grpc::StatusCode::DEADLINE_EXCEEDED;
  docv1::Document late = parsed();
  warnings = grparse::fold_pdf_form_widgets_from_backend(kBytes, soon(), &late, {},
                                                         grparse::PdfFormKeying::kGeometric);
  require(warnings.size() == 2 && warnings[0].ran_out_of_time && !warnings[1].ran_out_of_time,
          "a time limit is reported once for the page, however much it cost");
  ::unsetenv("GRPARSE_PDF_BACKEND");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "pdf-form-page-content-test", "the page content call and both keyings over the wire hold",
      {verify_the_call_asks_for_the_widget_pages_only,
       verify_words_without_lines_or_measures_are_named,
       verify_words_without_a_capital_height_are_named,
       verify_a_count_mismatch_names_the_page_of_a_one_page_call,
       verify_a_family_a_later_call_lacks_is_lacking,
       verify_the_handshake_sends_the_bytes_once_asked,
       verify_a_family_the_backend_lacks_is_named,
       verify_a_failed_call_leaves_the_widgets_and_the_reason,
       verify_the_step_keys_by_the_keying_asked_for});
}
