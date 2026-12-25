// What a streamed PDF carries of its unary conversion: the catalog, the form
// fields, the claims and the fallbacks.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_geometry.h"
#include "grparse/stream_delta.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace streaming_service_test {
namespace {

// A Document's form subtree in one comparable string: every field region
// and field item, and under each item the text its children name, so two
// documents compare equal only when the fields, their keys and their values
// agree.
std::string form_subtree(const docv1::Document& document) {
  const auto text_at = [&document](const std::string& ref) -> std::string {
    constexpr std::string_view prefix = "#/texts/";
    if (!ref.starts_with(prefix)) return ref;
    const int index = std::atoi(ref.c_str() + prefix.size());
    if (index < 0 || index >= document.texts_size()) return ref + " (no such text)";
    return document.texts(index).ShortDebugString();
  };
  std::string out;
  for (const auto& region : document.field_regions()) {
    out += "region " + region.ShortDebugString() + "\n";
  }
  for (const auto& item : document.field_items()) {
    out += "item " + item.ShortDebugString() + "\n";
    for (const auto& child : item.children()) out += "  " + text_at(child.ref()) + "\n";
  }
  return out;
}

}  // namespace

// One routed PDF through both surfaces: the inspector classifies it for the
// CV path, and a PDF backend reads one AcroForm widget in it. What
// ConvertSource puts on the Document beside the CV path's items (the
// inspector's source metadata, the route's typed warning) must reach the
// stream's reader as the same typed data on the complete event, and the
// widget must reach it as the same field item, in the repair event that
// brings the folded pages up to the whole document. Both routes are
// covered: the one settled by the inspector's trailer, and the one the
// info event settles while the inspector still reads.
void verify_streamed_cv_route_carries_what_the_unary_route_does() {
  grparse_test::ScopedPdfBackend pdf_backend;
  grparse_test::FakePdfPage form_page = grparse_test::text_page({"Form"});
  grparse_test::pdfv1::FormField field;
  field.set_kind(grparse_test::pdfv1::FORM_FIELD_KIND_TEXT);
  field.set_name("customer_name");
  field.set_value("Jordan Example");
  field.mutable_rect()->set_x0(300);
  field.mutable_rect()->set_y0(300);
  field.mutable_rect()->set_x1(450);
  field.mutable_rect()->set_y1(320);
  form_page.form_fields.push_back(field);
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {form_page, grparse_test::text_page({"Two"}), grparse_test::text_page({"Three"})});

  for (const bool settled_on_info : {false, true}) {
    const std::string route =
        settled_on_info ? "route settled on the info event" : "route settled on the trailer";
    FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
    // A recommendation that gives no reason covers the whole document, so
    // the stream submits the CV run before the inspector's trailer.
    if (settled_on_info) inspector.set_ocr_recommended(true);
    PdfInspectorServer inspector_server(&inspector);
    const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
    require(unary.status.ok(), route + ": unary parse failed: " + unary.status.error_message());
    const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
    require(stream.status.ok(), route + ": stream failed: " + stream.status.error_message());
    require_equal(stream.recognizer_calls, unary.recognizer_calls,
                  route + ": both surfaces recognize the same pages");
    require(!stream.events.empty() && stream.events.back().has_complete(),
            route + ": the stream closes with the complete event");
    for (const auto& event : stream.events) {
      require(!event.has_collector_document(),
              route + ": no collector document stands for the CV pages");
    }
    const docv1::Document& document = unary.response.response().document().doc();
    const auto& complete = stream.events.back().complete();

    require(document.source_meta().language() == "fr-FR",
            route + ": the unary Document takes the inspector's source metadata");
    require(complete.has_source_meta(),
            route + ": the complete event carries the inspector's source metadata");
    require_equal(complete.source_meta().ShortDebugString(),
                  document.source_meta().ShortDebugString(),
                  route + ": the stream's source metadata is the unary Document's");

    require(std::ranges::any_of(document.warnings(),
                                [](const docv1::CollectorWarning& warning) {
                                  return warning.code() == docv1::WARNING_CODE_ROUTED_TO_CV;
                                }),
            route + ": the unary Document says the inspector routed it to the CV path");
    require_equal(complete.typed_warnings_size(), document.warnings_size(),
                  route + ": the complete event carries as many typed warnings as the unary "
                          "Document");
    require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                  route + ": the string list stays in step with the typed one");
    for (int index = 0; index < document.warnings_size(); ++index) {
      // The one field that differs by design is the source: the unary
      // Document files a routed leg's warnings under the planned collector
      // (pdf), the complete event files all of its warnings under the CV
      // collector whose pages it closes.
      docv1::CollectorWarning expected = document.warnings(index);
      require_equal(expected.source().collector(), "pdf",
                    route + ": the unary Document files the routed leg's warnings under pdf");
      expected.mutable_source()->set_collector("grparse-cv");
      require_equal(complete.typed_warnings(index).ShortDebugString(),
                    expected.ShortDebugString(),
                    route + ": typed warning " + std::to_string(index) +
                        " is the unary Document's, code and message included");
      require_equal(complete.warnings(index), document.warnings(index).message(),
                    route + ": the string list carries the same message");
    }

    require_equal(document.field_items_size(), 1,
                  route + ": the unary Document holds the AcroForm widget");
    const docv1::Document streamed = rebuild_streamed_pdf(stream, route);
    require_equal(streamed.field_items_size(), 1,
                  route + ": the stream delivers the AcroForm widget as a field item");
    require_equal(form_subtree(streamed), form_subtree(document),
                  route + ": the streamed form subtree is the unary Document's");
    require(std::ranges::any_of(streamed.body().children(),
                                [&streamed](const docv1::RefItem& child) {
                                  return child.ref() == streamed.field_regions(0).self_ref();
                                }),
            route + ": the field region sits in the streamed body");
    require(omitted_steps(complete).empty(),
            route + ": the stream ran the widget step, so it names no step it left out");

    // A client that opts out of the repair event has nothing that could
    // carry a field item, so for it the step is still named as left out.
    const StreamPdfRun without_delta = run_stream_pdf(
        inspector_server.target(), false, "%PDF-in-memory", {}, false, /*repair_delta=*/false);
    require(without_delta.status.ok(),
            route + ": stream without the repair event failed: " +
                without_delta.status.error_message());
    require(omitted_steps(without_delta.events.back().complete()) ==
                std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS},
            route + ": without the repair event the widget step is named as left out");
  }
}

namespace {

bool warning_contains(const docv1::Document& document, std::string_view needle) {
  return std::ranges::any_of(document.warnings(), [&](const docv1::CollectorWarning& warning) {
    return warning.message().contains(needle);
  });
}

bool complete_warning_contains(const pipestream::parse::v1::DocumentComplete& complete,
                               std::string_view needle) {
  return std::ranges::any_of(complete.warnings(),
                             [&](const std::string& warning) { return warning.contains(needle); });
}

grparse_test::FakePdfPage cropped_text_page(const std::vector<std::string>& lines) {
  grparse_test::FakePdfPage page = grparse_test::text_page(lines);
  page.crop_box = std::vector<double>{36.0, 36.0, 576.0, 756.0};
  return page;
}

grparse_test::FakePdfCatalog backend_catalog_fixture() {
  grparse_test::FakePdfCatalog catalog;
  catalog.meta.emplace();
  catalog.meta->set_title("BackendTitle");
  catalog.meta->set_pdf_version("1.7");
  grparse_test::pdfv1::OutlineNode node;
  node.set_title("Intro");
  node.mutable_destination()->set_page_index(0);
  catalog.outline.push_back(node);
  return catalog;
}

void register_three_cropped_pages(grparse_test::ScopedPdfBackend& pdf_backend) {
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {cropped_text_page({"One"}), cropped_text_page({"Two"}), cropped_text_page({"Three"})});
  pdf_backend.backend().add_catalog("%PDF-in-memory", backend_catalog_fixture());
}

}  // namespace

// pdf-inspector already folded the catalog, so ConvertSource must not ask
// the PDF backend for the same families. A backend catalog with a distinct
// title would fill that empty field if the unary path still dialed it.
void verify_unary_inspector_catalog_skips_the_backend() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse with inspector catalog failed: " +
                                 unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require(document.source_meta().language() == "fr-FR",
          "the unary Document takes the inspector's source metadata");
  require(document.source_meta().title() != "BackendTitle",
          "the unary Document does not take the backend catalog when the inspector supplied one");
  require(!warning_contains(document, "PDF catalog not read"),
          "skipping the backend catalog read leaves no catalog warning");
}

// With no inspector, ConvertSource still fills catalog fields from the PDF
// backend.
void verify_unary_backend_catalog_fills_when_no_inspector_ran() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  const UnaryPdfRun unary = run_unary_pdf("");
  require(unary.status.ok(),
          "unary parse without an inspector failed: " + unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require_equal(document.source_meta().title(), std::string("BackendTitle"),
                "the unary Document takes the backend catalog title");
  require_equal(document.outline_size(), 1, "the unary Document takes the backend outline");
  require_equal(document.outline(0).title(), std::string("Intro"),
                "the backend outline title lands on the Document");
  require(document.pages().contains(1) && document.pages().at(1).has_media_size(),
          "the backend media size lands on the CV page");
}

// Streamed CV pages take the backend catalog when no inspector supplied
// one: page events carry media_size, the complete event carries the title,
// and the rebuilt pages keep the media size. Outline stays off the stream:
// DocumentComplete has no outline field, and the repair delta does not
// carry one.
void verify_streamed_backend_catalog_lands_on_pages() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  const StreamPdfRun stream = run_stream_pdf("");
  require(stream.status.ok(),
          "stream without an inspector failed: " + stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  bool page_had_media = false;
  for (const auto& event : stream.events) {
    if (event.has_page() && event.page().page_meta().has_media_size()) page_had_media = true;
  }
  require(page_had_media,
          "a streamed page event carries the backend media size once the catalog answered");
  const auto& complete = stream.events.back().complete();
  require(complete.has_source_meta(), "the complete event carries the backend source metadata");
  require_equal(complete.source_meta().title(), std::string("BackendTitle"),
                "the complete event's source metadata is the backend catalog's");
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "backend catalog");
  require(streamed.pages().contains(1) && streamed.pages().at(1).has_media_size(),
          "the rebuilt page keeps the backend media size");
}

// A client that opts out of the repair event leaves the stream with no
// fold. Catalog warnings from a backend that refused the families still
// have to reach the complete event.
void verify_stream_without_repair_keeps_catalog_warnings() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  pdf_backend.backend().refuse_catalog_reads();
  // Repeat: the catalog part used to be counted after CV submit, and a
  // fast finish with the repair event off could close the stream first.
  for (int attempt = 0; attempt < 12; ++attempt) {
    const StreamPdfRun stream =
        run_stream_pdf("", false, "%PDF-in-memory", {}, false, /*repair_delta=*/false);
    require(stream.status.ok(), "stream without the repair event failed: " +
                                    stream.status.error_message());
    require(!stream.events.empty() && stream.events.back().has_complete(),
            "the stream closes with the complete event");
    require(complete_warning_contains(stream.events.back().complete(), "PDF catalog not read"),
            "the complete event keeps the catalog warning when the fold is empty");
  }
}

// The inspector's trailer can arrive after CV pages have already gone out.
// Those page events cannot carry labels the inspector had not yet folded;
// the repair event still has to put the labels on the rebuilt Document.
// Page events that leave after note_cv_route records the catalog carry the
// labels themselves.
void verify_submitted_early_still_carries_inspector_page_labels() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  inspector.set_trailer_delay(1s);
  inspector.set_page_labels(true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "early CV stream failed: " + stream.status.error_message());
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "early inspector catalog");
  require(streamed.pages().contains(1) && streamed.pages().at(1).page_label() == "i",
          "the rebuilt first page keeps the inspector page label");
  require(streamed.pages().contains(2) && streamed.pages().at(2).page_label() == "ii",
          "the rebuilt second page keeps the inspector page label");
}

// When the route settles on the trailer, note_cv_route records the
// inspector catalog before any CV page is assembled, so every page event
// carries the labels.
void verify_streamed_inspector_page_labels_land_on_page_events() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_page_labels(true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "trailer-settled CV stream failed: " + stream.status.error_message());
  int labelled = 0;
  for (const auto& event : stream.events) {
    if (!event.has_page()) continue;
    require(event.page().page_meta().page_label() ==
                (event.page().page_number() == 1   ? "i"
                 : event.page().page_number() == 2 ? "ii"
                                                   : "iii"),
            "page event " + std::to_string(event.page().page_number()) +
                " carries the inspector page label");
    ++labelled;
  }
  require(labelled == 3, "every CV page event carried a page label");
}

namespace {

// Of the texts read from a document, those of `page` lead to `address`, and no
// others do.
template <typename Texts>
void require_links_on_page(const Texts& texts, int page, const std::string& address,
                           const std::string& surface) {
  require(!texts.empty(), surface + ": the pages have texts");
  for (const docv1::BaseTextItem& item : texts) {
    const docv1::TextItemBase* base = grparse::text_base_of(item);
    require(base != nullptr && !base->prov().empty(), surface + ": the text has a place");
    const bool linked = std::ranges::any_of(base->spans(), [&address](const auto& span) {
      return span.hyperlink() == address && span.range().start() == 0;
    });
    require(linked == (base->prov(0).page_no() == page),
            surface + ": \"" + base->text() + "\" on page " +
                std::to_string(base->prov(0).page_no()) + (linked ? " has" : " lacks") +
                " the link");
  }
}

}  // namespace

// The words of a page that recognition read are not the inspector's, but the
// links the file has over them are, on both surfaces.
void verify_links_of_the_file_are_on_the_words_read() {
  const std::string address = "https://example.invalid/two";
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.link_page(2, address);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse failed: " + unary.status.error_message());
  require_links_on_page(unary.response.response().document().doc().texts(), 2, address, "unary");
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream failed: " + stream.status.error_message());
  require_links_on_page(rebuild_streamed_pdf(stream, "links of the file").texts(), 2, address,
                        "stream");
}

// A document that is recognized as a whole has pages out while the inspector
// still reads its text. By then it has said what the file says of its pages, so
// they have their links, their printed numbers and the size of their sheet.
void verify_pages_ahead_of_the_inspector_have_what_the_file_says() {
  const std::string address = "https://example.invalid/two";
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  inspector.set_trailer_delay(1s);
  inspector.link_page(2, address);
  inspector.set_page_labels(true);
  PdfInspectorServer inspector_server(&inspector);
  std::chrono::steady_clock::time_point last_page_at;
  const StreamPdfRun stream = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&last_page_at](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page()) last_page_at = std::chrono::steady_clock::now();
      });
  require(stream.status.ok(), "early stream failed: " + stream.status.error_message());
  require(last_page_at < inspector.trailer_sent_at(), "the inspector is still reading");
  int pages = 0;
  for (const auto& event : stream.events) {
    if (!event.has_page()) continue;
    ++pages;
    require_links_on_page(event.page().texts(), 2, address, "page event");
    const docv1::PageItem& page = event.page().page_meta();
    require_equal(page.page_label(), std::string(event.page().page_number(), 'i'),
                  "the printed number of the page");
    require(page.media_size().width() == 500 && page.media_size().height() == 1000,
            "the size of its sheet, turned like the page");
  }
  require_equal(pages, 3, "every page goes out");
}

// One that lists no links, because it cannot read the file's dictionaries, does
// not keep the pages from being recognized.
void verify_an_inspector_without_metadata_holds_no_page() {
  for (const bool fails : {false, true}) {
    FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
    inspector.set_ocr_recommended(true);
    inspector.withhold_metadata();
    if (fails) inspector.fail_after_info();
    PdfInspectorServer inspector_server(&inspector);
    const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
    require(stream.status.ok(), "stream failed: " + stream.status.error_message());
    require_equal(stream.recognizer_calls, 3, "every page is recognized");
    require_equal(stream.events.back().complete().collector_failures_size(), fails ? 1 : 0,
                  "the complete event names an inspector that failed");
  }
}

// A PDF whose inspector is down is read by the CV path on both surfaces.
// The unary Document says so with a typed warning. The stream must say it
// too, in the same words, beside the failure entry it already carries: a
// client that reads warnings to learn how a document was read does not
// look in collector_failures.
void verify_streamed_pdf_fallback_is_a_typed_warning() {
  FailingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse with a down inspector failed: " +
                                 unary.status.error_message());
  const auto& unary_warnings = unary.response.response().document().doc().warnings();
  const auto fallback = [](const docv1::CollectorWarning& warning) {
    return warning.code() == docv1::WARNING_CODE_COLLECTOR_FALLBACK;
  };
  const auto said = std::ranges::find_if(unary_warnings, fallback);
  require(said != unary_warnings.end(), "the unary Document carries the typed fallback warning");

  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream with a down inspector failed: " +
                                  stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const auto& complete = stream.events.back().complete();
  require_equal(complete.collector_failures_size(), 1,
                "the complete event still names the failed inspector");
  const auto typed = std::ranges::find_if(complete.typed_warnings(), fallback);
  require(typed != complete.typed_warnings().end(),
          "the complete event carries the typed fallback warning");
  require_equal(typed->message(), said->message(),
                "the stream states the fallback in the unary Document's words");
  require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                "the string list stays in step with the typed one");
  require(std::ranges::find(complete.warnings(), said->message()) != complete.warnings().end(),
          "the string list carries the same message");
}

// The stream starts the CV run on an info event that recommends OCR for
// the whole document, before the inspector has finished. An inspector that
// then fails is a failure entry, and it must be a typed warning too: the
// pages were read without the inspector's result.
void verify_inspector_failure_after_an_early_cv_start_is_a_typed_warning() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  inspector.fail_after_info();
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream whose inspector died failed: " +
                                  stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const auto& complete = stream.events.back().complete();
  require_equal(complete.collector_failures_size(), 1,
                "the complete event names the failed inspector");
  const auto typed = std::ranges::find_if(
      complete.typed_warnings(), [](const docv1::CollectorWarning& warning) {
        return warning.code() == docv1::WARNING_CODE_COLLECTOR_FALLBACK;
      });
  require(typed != complete.typed_warnings().end(),
          "the complete event carries the typed fallback warning");
  require(typed->message().contains("inspector died after its info event") &&
              typed->message().contains("already reading the document"),
          "it says what failed and that recognition had already started: " + typed->message());
  require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                "the string list stays in step with the typed one");
}

// Document.claims is the unary merge's record of each collector's
// document-level account, kept because the merge resolves between them.
// The stream merges nothing, so it carries no claim list; what each claim
// of a CV-read PDF holds is on the complete event under the same
// attribution: the service's own origin, and the inspector's source
// metadata with every field naming the collector the claim names.
void verify_stream_carries_what_the_unary_claims_hold() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse failed: " + unary.status.error_message());
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream failed: " + stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const docv1::Document& document = unary.response.response().document().doc();
  const auto& complete = stream.events.back().complete();

  int source_meta_claims = 0;
  int origin_claims = 0;
  for (const docv1::CollectorClaim& claim : document.claims()) {
    const std::string who = claim.source().collector();
    require(claim.page_styles_size() == 0 && !claim.has_email() && !claim.has_media(),
            "a CV-read PDF's claims hold an origin or source metadata only: " + who);
    if (claim.has_source_meta()) {
      ++source_meta_claims;
      docv1::DocumentMeta streamed = complete.source_meta();
      require(streamed.field_sources_size() > 0,
              "the stream attributes the source metadata field by field");
      for (const docv1::FieldSource& field : streamed.field_sources()) {
        require_equal(field.source().collector(), who,
                      "source_meta." + field.field() + " names the collector the claim names");
      }
      streamed.clear_field_sources();
      require_equal(streamed.ShortDebugString(), claim.source_meta().ShortDebugString(),
                    "the complete event's source metadata is the claim's account");
    }
    if (claim.has_origin()) {
      ++origin_claims;
      require_equal(who, std::string("grparse"), "the only origin claim is the service's own");
      require_equal(complete.origin().filename(), claim.origin().filename(),
                    "the complete event's origin names the claim's file");
      require(complete.origin().binary_hash() == claim.origin().binary_hash(),
              "the complete event's origin carries the claim's content hash");
    }
  }
  require_equal(source_meta_claims, 1, "the unary Document holds the inspector's one claim");
  require_equal(origin_claims, 1, "the unary Document holds the service's one claim");
}

// The inspector's fast path: the PDF's collector Document carries the form
// subtree ConvertSource builds, and a client that folds the pages gets the
// same from the repair event.
void verify_streamed_fast_path_carries_the_form_fields() {
  grparse_test::ScopedPdfBackend pdf_backend;
  grparse_test::FakePdfPage form_page = grparse_test::text_page({"Form"});
  grparse_test::pdfv1::FormField field;
  field.set_kind(grparse_test::pdfv1::FORM_FIELD_KIND_TEXT);
  field.set_name("customer_name");
  field.set_value("Jordan Example");
  field.mutable_rect()->set_x0(300);
  field.mutable_rect()->set_y0(300);
  field.mutable_rect()->set_x1(450);
  field.mutable_rect()->set_y1(320);
  form_page.form_fields.push_back(field);
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {form_page, grparse_test::text_page({"Two"}), grparse_test::text_page({"Three"})});

  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "fast path: unary parse failed: " + unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require_equal(document.field_items_size(), 1,
                "fast path: the unary Document holds the AcroForm widget");

  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "fast path: stream failed: " + stream.status.error_message());
  const docv1::Document* whole = nullptr;
  for (const auto& event : stream.events) {
    if (event.has_collector_document()) whole = &event.collector_document().document();
  }
  require(whole != nullptr, "fast path: the text PDF's collector Document streams");
  require_equal(form_subtree(*whole), form_subtree(document),
                "fast path: the collector Document's form subtree is the unary Document's");
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "fast path");
  require_equal(form_subtree(streamed), form_subtree(document),
                "fast path: the folded pages and the repair event rebuild the same form subtree");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "fast path: the stream ran the widget step");

  // Slimmed, the collector Document leaves the form subtree to the repair
  // event with everything else the events rebuild.
  const StreamPdfRun slim = run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory",
                                           {}, /*slim_collector_documents=*/true);
  require(slim.status.ok(), "fast path, slim: stream failed: " + slim.status.error_message());
  require_equal(form_subtree(rebuild_streamed_pdf(slim, "fast path, slim")),
                form_subtree(document),
                "fast path, slim: the events alone rebuild the form subtree");
}

// omitted_steps names a step ConvertSource would have run for the same
// document on the same deployment only when the stream did not run it:
// nothing when neither a PDF backend nor the enrichment peer is configured,
// nothing when the stream ran both (whatever they found), and each step
// when the stream had no event to deliver it on.
void verify_stream_names_the_unary_steps_it_does_not_run() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  {
    const StreamPdfRun run = run_stream_pdf(inspector_server.target());
    require(run.status.ok(), "plain stream failed: " + run.status.error_message());
    require(run.events.back().complete().omitted_steps_size() == 0,
            "a deployment with neither peer has no step for the stream to leave out");
  }
  {
    // The Document has no picture to send, so the leg runs and dials nobody.
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, "127.0.0.1:1");
    require(run.status.ok(), "enrich-configured stream failed: " + run.status.error_message());
    require(omitted_steps(run.events.back().complete()).empty(),
            "with the enrichment peer configured the stream runs the leg and names nothing");
  }
  {
    grparse_test::ScopedPdfBackend pdf_backend;
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, "127.0.0.1:1");
    require(run.status.ok(), "fully configured stream failed: " + run.status.error_message());
    require(run.events.front().has_collector_document(),
            "the text PDF takes the inspector's fast path");
    // The backend was asked for the widgets (it holds no such document, and
    // the complete event says the form could not be read), and the
    // enrichment leg ran over a Document with nothing to send.
    const auto& complete = run.events.back().complete();
    require(omitted_steps(complete).empty(), "a fast-path PDF had both steps run");
    require(std::ranges::any_of(complete.typed_warnings(),
                                [](const docv1::CollectorWarning& warning) {
                                  return warning.code() ==
                                         docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE;
                                }),
            "a widget read that failed is said on the complete event, typed");
  }
  {
    // Slimmed and without the repair event, nothing on the stream carries
    // an item the steps would change, so neither runs and both are named.
    grparse_test::ScopedPdfBackend pdf_backend;
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                       /*slim_collector_documents=*/true, /*repair_delta=*/false, "127.0.0.1:1");
    require(run.status.ok(), "slim stream without the repair event failed: " +
                                 run.status.error_message());
    require(omitted_steps(run.events.back().complete()) ==
                std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS,
                            pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT},
            "a stream with no event to deliver them on names both steps");
  }
}

}  // namespace streaming_service_test
