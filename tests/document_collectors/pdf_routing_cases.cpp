// What the pdf collector's verdicts decide: the fast path, or the pages to
// recognize.

#include "cases.h"
#include "pdf_fakes.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace document_collectors_test {

void verify_pdf_scanned_reports_the_ocr_page_set() {
  FakePdfService service(pdfv1::PDF_TYPE_SCANNED, {1, 2, 3});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "scanned pdf collection succeeds: " + result.outcome.error);
  require(result.classification.pdf_class == grparse::PdfClass::kScanned,
          "the scanned classification is captured");
  require(result.classification.pages_needing_ocr ==
              std::vector<int>({1, 2, 3}),
          "the OCR page set passes through 1-indexed, as on the wire");
  const auto decision = grparse::route_pdf_by_classification(result.classification);
  require(!decision.fast_path && decision.ocr_pages == std::vector<int>({1, 2, 3}),
          "a scanned document routes its page set to the CV path");
}

void verify_pdf_routing_decision_logic() {
  grparse::PdfClassification unseen;
  const auto no_answer = grparse::route_pdf_by_classification(unseen);
  require(!no_answer.fast_path && no_answer.ocr_pages.empty(),
          "no classification leaves the CV heuristic in charge");

  grparse::PdfClassification text_based;
  text_based.pdf_class = grparse::PdfClass::kTextBased;
  require(grparse::route_pdf_by_classification(text_based).fast_path,
          "text-based with no OCR pages is the fast path");
  require(grparse::route_pdf_for_request(text_based, {}).fast_path,
          "a request without formula or code enrichment keeps the fast path");
  const auto enriched = grparse::route_pdf_for_request(text_based, {.needs_layout_items = true});
  require(!enriched.fast_path && enriched.ocr_pages.empty() && !enriched.force_ocr,
          "formula or code enrichment takes a text-based document through layout, "
          "reading its text layer");

  grparse::PdfClassification garbled_text = text_based;
  garbled_text.pages_needing_ocr = {4};
  const auto not_fast = grparse::route_pdf_by_classification(garbled_text);
  require(!not_fast.fast_path && not_fast.ocr_pages == std::vector<int>({4}),
          "a text-based document with an OCR page is not the fast path");

  grparse::PdfClassification mixed;
  mixed.pdf_class = grparse::PdfClass::kMixed;
  mixed.pages_needing_ocr = {2, 5};
  const auto mixed_decision = grparse::route_pdf_by_classification(mixed);
  require(!mixed_decision.fast_path &&
              mixed_decision.ocr_pages == std::vector<int>({2, 5}),
          "a mixed document routes exactly the named pages");

  grparse::PdfClassification incoherent;
  incoherent.pdf_class = grparse::PdfClass::kImageBased;
  const auto fallback = grparse::route_pdf_by_classification(incoherent);
  require(!fallback.fast_path && fallback.ocr_pages.empty(),
          "an OCR-needing classification with no page set falls back to the heuristic");

  // The PF2-character-sheet shape: TEXT_BASED at full confidence, no pages
  // named, but the trailer flagged the text layer as untrustworthy. The
  // extraction must not become the parse result.
  grparse::PdfClassification garbled_encoding = text_based;
  garbled_encoding.encoding_issues = true;
  const auto declined = grparse::route_pdf_by_classification(garbled_encoding);
  require(!declined.fast_path && declined.ocr_pages.empty() && declined.force_ocr,
          "text-based with encoding issues is not the fast path and forces "
          "recognition in place of the untrustworthy layer");
  require(!grparse::route_pdf_by_classification(text_based).force_ocr &&
              !mixed_decision.force_ocr,
          "without encoding issues nothing escalates to forced recognition");

  grparse::PdfClassification empty_fold = text_based;
  empty_fold.empty_body = true;
  require(!grparse::route_pdf_by_classification(empty_fold).fast_path,
          "a text-based document whose fold carried no body is not the fast path");

  grparse::PdfClassification garbled_mixed = mixed;
  garbled_mixed.encoding_issues = true;
  require(grparse::route_pdf_by_classification(garbled_mixed).force_ocr,
          "encoding issues force recognition for every classification");
}

// PdfInfo.ocr_recommended answers about the whole document, so it refuses
// the fast path and forces recognition on every page, except on a MIXED
// document that names its pages and whose only reason is SCANNED_PAGES: the
// named pages are then all the recommendation covers. Any other reason, or
// none (an inspector older than the reasons field), keeps the forced route.
void verify_pdf_ocr_recommendation_routing() {
  grparse::PdfClassification newspaper;
  newspaper.pdf_class = grparse::PdfClass::kTextBased;
  newspaper.ocr_recommended = true;
  const auto declined = grparse::route_pdf_by_classification(newspaper);
  require(!declined.fast_path && declined.ocr_pages.empty() && declined.force_ocr,
          "a text-based document recommended for OCR is not the fast path and forces "
          "recognition on every page");

  // The quickstart sample's shape: a born-digital page and a scanned one.
  grparse::PdfClassification text_beside_scan;
  text_beside_scan.pdf_class = grparse::PdfClass::kMixed;
  text_beside_scan.pages_needing_ocr = {2};
  text_beside_scan.ocr_recommended = true;
  text_beside_scan.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages};
  const auto mixed = grparse::route_pdf_by_classification(text_beside_scan);
  require(!mixed.fast_path && !mixed.force_ocr && mixed.ocr_pages == std::vector<int>({2}),
          "a mixed document recommended for its scanned pages alone keeps the recommendation "
          "on the pages it names, and the text pages keep their layers");

  // A request for recognition of every page leaves no text page its layer, and
  // the document's warning does not say otherwise.
  const auto said = [&text_beside_scan](const grparse::PdfRouteDecision& route) {
    return grparse::cv_route_warning(text_beside_scan, route, false).message;
  };
  const std::string recommended =
      "pdf inspector classified the document as mixed; it recommended OCR for the scanned pages "
      "it named";
  grparse_test::require_equal(
      said(mixed),
      recommended + ", and the other pages keep their text layers; recognition restricted to "
                    "the 1 page(s) needing OCR",
      "the warning of the recommendation alone");
  grparse_test::require_equal(
      said(grparse::route_pdf_for_request(text_beside_scan, {.forces_ocr = true})),
      recommended + "; the request asked for recognition on every page in place of the embedded "
                    "layer",
      "the warning of a request for every page");

  // A form whose text sits over a page-sized background image: detection
  // names the scanned page, but the recommendation also covers the others.
  grparse::PdfClassification template_form = text_beside_scan;
  template_form.ocr_recommendation_reasons = {
      grparse::OcrRecommendationReason::kScannedPages,
      grparse::OcrRecommendationReason::kTextOverPageImage};
  const auto form = grparse::route_pdf_by_classification(template_form);
  require(!form.fast_path && form.force_ocr && form.ocr_pages == std::vector<int>({2}),
          "a mixed document whose recommendation covers text over a page image forces "
          "recognition on every page");

  grparse::PdfClassification older_inspector = text_beside_scan;
  older_inspector.ocr_recommendation_reasons.clear();
  require(grparse::route_pdf_by_classification(older_inspector).force_ocr,
          "a recommendation that gives no reason, as an older inspector sends it, forces "
          "recognition on every page");

  grparse::PdfClassification ocr_layer = text_beside_scan;
  ocr_layer.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages,
                                          grparse::OcrRecommendationReason::kScanOcrLayer};
  require(grparse::route_pdf_by_classification(ocr_layer).force_ocr,
          "a scan's own OCR layer is recommended over on every page");

  grparse::PdfClassification unknown_reason = text_beside_scan;
  unknown_reason.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kUnknown};
  require(grparse::route_pdf_by_classification(unknown_reason).force_ocr,
          "a reason this build does not know forces recognition on every page");

  grparse::PdfClassification unnamed = template_form;
  unnamed.pages_needing_ocr.clear();
  unnamed.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages};
  const auto unnamed_route = grparse::route_pdf_by_classification(unnamed);
  require(!unnamed_route.fast_path && unnamed_route.force_ocr && unnamed_route.ocr_pages.empty(),
          "a mixed document recommended for OCR that names no page forces recognition on "
          "every page");

  grparse::PdfClassification newspaper_with_scan = newspaper;
  newspaper_with_scan.pages_needing_ocr = {2};
  require(grparse::route_pdf_by_classification(newspaper_with_scan).force_ocr,
          "a text-based document's recommendation covers every page even when it names one");

  grparse::PdfClassification garbled_beside_scan = text_beside_scan;
  garbled_beside_scan.encoding_issues = true;
  require(grparse::route_pdf_by_classification(garbled_beside_scan).force_ocr,
          "encoding issues still force recognition on a mixed document that names its pages");

  // What the info event alone settles: a forcing recommendation stays
  // forcing whatever the pages and the trailer add, and the named-scans
  // shape is left to the trailer, since its page set can still grow.
  require(grparse::pdf_info_forces_ocr(newspaper) && grparse::pdf_info_forces_ocr(template_form) &&
              grparse::pdf_info_forces_ocr(older_inspector) &&
              grparse::pdf_info_forces_ocr(ocr_layer) &&
              grparse::pdf_info_forces_ocr(unknown_reason),
          "an info event recommending OCR beyond the named scans settles the forced route");
  require(!grparse::pdf_info_forces_ocr(text_beside_scan) && !grparse::pdf_info_forces_ocr(unnamed),
          "a recommendation about scanned pages alone waits for the trailer");
  grparse::PdfClassification unrecommended = newspaper;
  unrecommended.ocr_recommended = false;
  require(!grparse::pdf_info_forces_ocr(unrecommended),
          "an info event without a recommendation settles nothing");
  for (const auto* settled : {&newspaper, &template_form, &older_inspector, &ocr_layer,
                              &unknown_reason}) {
    grparse::PdfClassification finished = *settled;
    finished.pages_needing_ocr.push_back(3);
    const auto route = grparse::route_pdf_by_classification(finished);
    require(route.force_ocr && !route.fast_path,
            "whatever pages the stream adds, an info-settled route stays forced");
  }

  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  service.set_ocr_recommended(true);
  service.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_DENSE_LAYOUT});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.ocr_recommended && result.classification.pages_needing_ocr.empty(),
          "the info event's ocr_recommended rides the classification without naming pages");
  require(result.classification.ocr_recommendation_reasons ==
              std::vector<grparse::OcrRecommendationReason>(
                  {grparse::OcrRecommendationReason::kDenseLayout}),
          "the info event's reasons ride the classification");
  require(!grparse::route_pdf_by_classification(result.classification).fast_path,
          "the collected recommendation refuses the fast path");

  FakePdfService scanned(pdfv1::PDF_TYPE_MIXED, {2});
  scanned.set_ocr_recommended(true);
  scanned.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES,
                                          pdfv1::OCR_RECOMMENDATION_REASON_TEXT_OVER_PAGE_IMAGE,
                                          pdfv1::OCR_RECOMMENDATION_REASON_UNSPECIFIED});
  ServerFixture scanned_server(&scanned);
  const auto mapped = grparse::collect_pdf(scanned_server.channel(), "%PDF-fake");
  require(mapped.outcome.success, "pdf collection succeeds: " + mapped.outcome.error);
  require(mapped.classification.ocr_recommendation_reasons ==
              std::vector<grparse::OcrRecommendationReason>(
                  {grparse::OcrRecommendationReason::kScannedPages,
                   grparse::OcrRecommendationReason::kTextOverPageImage,
                   grparse::OcrRecommendationReason::kUnknown}),
          "each wire reason maps to its typed reason, and an unspecified one to unknown");
  require(grparse::route_pdf_by_classification(mapped.classification).force_ocr,
          "the collected template-form recommendation forces recognition on every page");
}

void verify_pdf_encoding_issues_defeat_the_fast_path() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*encoding_issues=*/true);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.pdf_class == grparse::PdfClass::kTextBased,
          "the classification itself is still text-based");
  require(result.classification.encoding_issues,
          "the trailer's has_encoding_issues rides the classification");
  bool warned = false;
  for (const auto& warning : result.outcome.warnings) {
    if (warning.message.contains("encoding issues")) warned = true;
  }
  require(warned, "the untrustworthy text layer is warned about");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path,
          "a text-based classification with encoding issues does not fast-path");
  require(route.force_ocr,
          "the declined fast path escalates to forced recognition, skipping "
          "the digital extraction of the flagged layer");
}

// court/4669632 and the acm-text papers: the trailer's flag is about a few
// pages, each named by its own event. Those pages lose their layer; the
// exact text of the others stays.
void verify_encoding_issues_on_named_pages_distrust_only_those() {
  grparse::PdfClassification classification;
  classification.pdf_class = grparse::PdfClass::kTextBased;
  classification.encoding_issues = true;
  classification.encoding_pages = {4, 9};
  classification.readable_encoding_pages = {4};
  classification.pages_needing_ocr = {4, 9, 12};
  const auto route = grparse::route_pdf_by_classification(classification);
  require(!route.fast_path && !route.force_ocr, "the document goes to CV and no page is forced");
  require(route.ocr_pages == std::vector<int>{4, 9, 12} && route.distrusted_layers == std::vector<int>{4, 9} &&
              route.layers_to_check == std::vector<int>{4},
          "the named pages alone are recognized, and the readable one is checked first");
}

namespace {

// Serves a scripted FULL stream for the routing guards: TEXT_BASED with no
// OCR pages on info, then the given page events, the given fold, and a
// trailer carrying the given extraction verdicts and invisible-text flag.
class ScriptedPdfService final : public pdfv1::PdfParseService::Service {
 public:
  ScriptedPdfService(std::vector<pdfv1::PageMarkdown> pages, docv1::Document document,
                     std::vector<uint32_t> extraction_ocr_pages, bool invisible_text)
      : pages_(std::move(pages)),
        document_(std::move(document)),
        extraction_ocr_pages_(std::move(extraction_ocr_pages)),
        invisible_text_(invisible_text) {}

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_confidence(1.0F);
    event.mutable_info()->set_page_count(static_cast<uint32_t>(pages_.size()));
    stream->Write(event);
    for (const auto& page : pages_) {
      event.Clear();
      *event.mutable_page() = page;
      stream->Write(event);
    }
    event.Clear();
    *event.mutable_document() = document_;
    stream->Write(event);
    event.Clear();
    auto* status = event.mutable_status();
    status->set_pages_extracted(static_cast<uint32_t>(pages_.size()));
    for (const uint32_t page : extraction_ocr_pages_) {
      auto* reasons = status->add_extraction_ocr_reasons();
      reasons->set_page(page);
      reasons->add_reasons(pdfv1::OCR_REASON_SUSPECTED_GARBLED);
    }
    status->set_has_invisible_text(invisible_text_);
    status->set_has_encoding_issues(std::ranges::any_of(
        pages_, [](const pdfv1::PageMarkdown& page) { return page.encoding_issues(); }));
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  std::vector<pdfv1::PageMarkdown> pages_;
  docv1::Document document_;
  std::vector<uint32_t> extraction_ocr_pages_;
  bool invisible_text_;
};

pdfv1::PageMarkdown pdf_page(uint32_t page_no, const std::string& markdown,
                             bool needs_ocr = false) {
  pdfv1::PageMarkdown page;
  page.set_page_no(page_no);
  page.set_markdown(markdown);
  page.set_needs_ocr(needs_ocr);
  return page;
}

}  // namespace

// The OCRmyPDF shape: a page image behind an invisible OCR layer on every
// page. Detection counts the hidden text and says TEXT_BASED with no OCR
// pages; extraction leaves the hidden layer out, so every page is empty and
// the fold's only text sits in the invisible layer.
void verify_pdf_searchable_scan_refuses_the_fast_path() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* hidden = document.add_texts()->mutable_text()->mutable_base();
  hidden->set_self_ref("#/texts/0");
  hidden->set_content_layer(docv1::CONTENT_LAYER_INVISIBLE);
  hidden->set_text("the scanned contract's OCR layer");
  ScriptedPdfService service({pdf_page(1, ""), pdf_page(2, "  \n")}, document, {},
                             /*invisible_text=*/true);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.invisible_text,
          "the trailer's has_invisible_text rides the classification");
  require(result.classification.empty_body,
          "a fold whose only text is invisible has no body");
  require(result.classification.pages_needing_ocr == std::vector<int>({1, 2}),
          "every empty page of a document that drew invisible text needs OCR");
  bool warned = false;
  for (const auto& warning : result.outcome.warnings) {
    if (warning.message.contains("invisible text")) warned = true;
  }
  require(warned, "the invisible text layer is warned about");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && route.ocr_pages == std::vector<int>({1, 2}),
          "a searchable scan routes its pages to recognition instead of fast-pathing");
}

// A mostly-text document whose scanned page the 8-page detection sample
// missed: the empty page drew a picture, a garbled page is convicted by the
// pass that read it, and a blank page that is neither stays out.
void verify_pdf_extraction_verdicts_name_ocr_pages() {
  docv1::Document document = canned_document("pdf");
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->add_prov()->set_page_no(2);
  ScriptedPdfService service(
      {pdf_page(1, "# report"), pdf_page(2, ""), pdf_page(3, "8VceZWZTReV", /*needs_ocr=*/true),
       pdf_page(4, "body"), pdf_page(5, "")},
      document, /*extraction_ocr_pages=*/{4}, /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(!result.classification.empty_body && !result.classification.invisible_text,
          "a fold with body text is not empty");
  require(result.classification.pages_needing_ocr == std::vector<int>({2, 3, 4}),
          "the pictured empty page, the needs_ocr page, and the trailer's verdict page "
          "need OCR; the blank page does not");
  require(!grparse::route_pdf_by_classification(result.classification).fast_path,
          "a text-based document with extraction verdicts does not fast-path");
}

// The encoding verdict page by page: page 1 has a bad glyph in good words,
// page 2 is a broken font, page 3 has bad glyphs and is a scan besides, page
// 4 has good words and no verdict, page 5 is broken with no score and no
// verdict (court/2970254 page 3), and page 6 is broken by its score alone
// (court/4669632 page 29).
void verify_pdf_encoding_verdicts_are_kept_by_page() {
  auto bad_glyph = pdf_page(1, "the sum \uFFFD of");
  bad_glyph.set_encoding_issues(true);
  bad_glyph.set_garble_score(0.02);
  auto broken_font = pdf_page(2, "8VceZWZTReV", /*needs_ocr=*/true);
  broken_font.set_ocr_reason(pdfv1::OCR_REASON_SUSPECTED_GARBLED);
  broken_font.set_encoding_issues(true);
  broken_font.set_garble_score(0.47);
  auto scan = pdf_page(3, "the \uFFFD", /*needs_ocr=*/true);
  scan.set_ocr_reason(pdfv1::OCR_REASON_SCANNED);
  scan.set_encoding_issues(true);
  scan.set_garble_score(0.02);
  auto clean = pdf_page(4, "body");
  clean.set_garble_score(0.02);
  auto silent = pdf_page(5, "8VceZWZTReV");
  auto scored = pdf_page(6, "8VceZWZTReV");
  scored.set_garble_score(0.77);
  ScriptedPdfService service({bad_glyph, broken_font, scan, clean, silent, scored}, canned_document("pdf"), {},
                             /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && !route.force_ocr, "recognition is decided page by page");
  const std::vector<int> all{1, 2, 3, 4, 5, 6};
  require(route.ocr_pages == all && route.distrusted_layers == all, "one broken page puts every layer in doubt");
  require(route.layers_to_check == std::vector<int>({1, 4}), "only the pages with good words have a layer to check");
}

// No OCR verdict anywhere, but the fold came back with nothing in it: an
// empty Document for a document with pages is not a parse result.
void verify_pdf_empty_fold_refuses_the_fast_path() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  ScriptedPdfService service({pdf_page(1, "")}, document, {}, /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.empty_body && result.classification.pages_needing_ocr.empty(),
          "an empty fold is flagged without inventing OCR pages");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && route.ocr_pages.empty(),
          "an empty fold leaves the CV path's own heuristic in charge");
}

}  // namespace document_collectors_test
