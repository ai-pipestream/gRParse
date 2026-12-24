#include "grparse/document_collectors.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "collector_support.h"
#include "grparse/document_geometry.h"
#include "grparse/table_cell_offsets.h"
#include "grparse/table_grid_shape.h"
#include "grparse/track_validation.h"

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::pipestream::pdf::v1;

namespace grparse {

namespace {

void add_ocr_page(uint32_t page, std::set<int>* pages) {
  // Page 0 is never a page (the wire rejects it in requests, and it names
  // the whole-document password fallback on a page event); drop it so a
  // buggy server cannot inject it into the scheduler.
  if (page >= 1 && page <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    pages->insert(static_cast<int>(page));
  }
}

// The links in the file's metadata that lead somewhere.
std::vector<PdfHyperlinkRegion> links_of(const pdfv1::PdfMetadata& metadata) {
  std::vector<PdfHyperlinkRegion> links;
  for (const pdfv1::LinkTarget& link : metadata.links()) {
    if (!link.has_rect() || (link.uri().empty() && link.dest_page_no() == 0)) continue;
    PdfHyperlinkRegion region;
    region.page_no = static_cast<int>(link.page_no());
    region.bbox.set_l(link.rect().x());
    region.bbox.set_b(link.rect().y());
    region.bbox.set_r(link.rect().x() + link.rect().width());
    region.bbox.set_t(link.rect().y() + link.rect().height());
    region.bbox.set_coord_origin(docv1::COORD_ORIGIN_BOTTOMLEFT);
    region.uri = link.uri();
    if (link.uri().empty()) region.dest_page_no = static_cast<int>(link.dest_page_no());
    links.push_back(std::move(region));
  }
  return links;
}

// The size of a page as it is shown: the crop box as far as it lies in the
// media box, turned like the page. Nothing for a page without a box.
std::optional<docv1::Size> shown_size(const pdfv1::PageGeometry& page) {
  const auto is_box = [](const pdfv1::Rect& box) { return box.width() > 0 && box.height() > 0; };
  const pdfv1::Rect& crop = page.crop_box();
  const pdfv1::Rect& media = is_box(page.media_box()) ? page.media_box() : crop;
  if (!is_box(media)) return std::nullopt;
  double width = std::min(media.x() + media.width(), crop.x() + crop.width()) -
                 std::max(media.x(), crop.x());
  double height = std::min(media.y() + media.height(), crop.y() + crop.height()) -
                  std::max(media.y(), crop.y());
  if (width <= 0 || height <= 0) {
    width = media.width();
    height = media.height();
  }
  return turned_size(width, height, static_cast<int>(page.rotation()));
}

// What the file's metadata states of its pages: the links, and what the
// inspector's Document will have of each page at the end. Its printed number,
// its sheet when that has another size than what is shown, and its unit when
// that is not the point.
PdfCatalog catalog_of_pages(std::vector<PdfHyperlinkRegion> links,
                            const pdfv1::PdfMetadata& metadata) {
  PdfCatalog catalog;
  catalog.hyperlinks = std::move(links);
  for (const pdfv1::PageGeometry& page : metadata.pages()) {
    const int page_no = static_cast<int>(page.page_no());
    PdfPageCatalog& listed = catalog.pages[page_no];
    listed.page_no = page_no;
    listed.size = shown_size(page);
    if (!page.label().empty()) listed.page_label = page.label();
    const pdfv1::Rect& sheet = page.media_box();
    const pdfv1::Rect& crop = page.crop_box();
    if (page.has_media_box() && page.has_crop_box() &&
        (sheet.width() != crop.width() || sheet.height() != crop.height())) {
      listed.media_size =
          turned_size(sheet.width(), sheet.height(), static_cast<int>(page.rotation()));
    }
    if (page.user_unit() > 0 && page.user_unit() != 1) listed.user_unit = page.user_unit();
  }
  return catalog;
}

// How far a page's letters may sit from natural language before its words
// are taken to be wrong. Over the corpus eval, pages with some bad glyphs in
// good text score at most 0.06 and broken fonts from 0.17 up.
constexpr double kReadableGarbleScore = 0.12;

// What the inspector's encoding verdict means page by page. Once one page is
// convicted, every page of the document is in doubt: the fonts are shared,
// and a page with a broken one is not always named (court/2970254 page 3).
class EncodingVerdicts {
 public:
  void judge(const pdfv1::PageMarkdown& page) {
    const bool garbled = page.needs_ocr() && page.ocr_reason() == pdfv1::OCR_REASON_SUSPECTED_GARBLED;
    if (page.needs_ocr() && !garbled) needs_ocr_otherwise(page.page_no());
    named_ = named_ || page.encoding_issues() || garbled;
    add_ocr_page(page.page_no(), &pages_);
    if (page.has_garble_score() && page.garble_score() < kReadableGarbleScore) {
      add_ocr_page(page.page_no(), &readable_);
    }
  }

  // The page goes to recognition whatever its encoding is like.
  void needs_ocr_otherwise(uint32_t page) { add_ocr_page(page, &otherwise_); }

  void settle(std::set<int>* ocr_pages, PdfClassification* classification) const {
    if (!classification->encoding_issues || !named_) return;
    ocr_pages->insert(pages_.begin(), pages_.end());
    classification->encoding_pages.assign(pages_.begin(), pages_.end());
    std::ranges::set_difference(readable_, otherwise_,
                                std::back_inserter(classification->readable_encoding_pages));
  }

 private:
  bool named_ = false;
  std::set<int> pages_;
  std::set<int> readable_;
  std::set<int> otherwise_;
};

bool blank(const std::string& text) {
  return std::ranges::all_of(text, [](unsigned char c) { return std::isspace(c) != 0; });
}

bool in_body(docv1::ContentLayer layer) {
  return layer == docv1::CONTENT_LAYER_BODY || layer == docv1::CONTENT_LAYER_UNSPECIFIED;
}

// Whether the fold carries anything a reader would call content: a body
// text that is not blank, or a body table. Pictures do not count, because a
// page image with nothing read off it is exactly the scan this guards.
bool has_body_content(const docv1::Document& document) {
  for (const auto& item : document.texts()) {
    const docv1::TextItemBase* base = text_base_of(item);
    if (base != nullptr && in_body(base->content_layer()) && !blank(base->text())) return true;
  }
  return std::ranges::any_of(document.tables(), [](const docv1::TableItem& table) {
    return in_body(table.content_layer());
  });
}

OcrRecommendationReason ocr_recommendation_reason(pdfv1::OcrRecommendationReason reason) {
  switch (reason) {
    case pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES:
      return OcrRecommendationReason::kScannedPages;
    case pdfv1::OCR_RECOMMENDATION_REASON_SCAN_OCR_LAYER:
      return OcrRecommendationReason::kScanOcrLayer;
    case pdfv1::OCR_RECOMMENDATION_REASON_TEXT_OVER_PAGE_IMAGE:
      return OcrRecommendationReason::kTextOverPageImage;
    case pdfv1::OCR_RECOMMENDATION_REASON_DENSE_LAYOUT:
      return OcrRecommendationReason::kDenseLayout;
    default:
      return OcrRecommendationReason::kUnknown;
  }
}

// A MIXED document whose OCR recommendation gives the scanned pages as its
// only reason: the recommendation is about the pages it names, if any.
bool recommends_only_named_scans(const PdfClassification& classification) {
  const auto& reasons = classification.ocr_recommendation_reasons;
  return classification.pdf_class == PdfClass::kMixed && !reasons.empty() &&
         std::ranges::all_of(reasons, [](OcrRecommendationReason reason) {
           return reason == OcrRecommendationReason::kScannedPages;
         });
}

}  // namespace

bool pdf_info_forces_ocr(const PdfClassification& info) {
  // route_pdf_by_classification forces OCR on a recommendation unless the
  // recommendation names its pages; the reasons and the class are final on
  // info, while the page set can still grow. So only a recommendation that
  // could never be the named-scans exception is settled here.
  return info.ocr_recommended && !recommends_only_named_scans(info);
}

const char* pdf_class_name(PdfClass pdf_class) {
  switch (pdf_class) {
    case PdfClass::kTextBased: return "text-based";
    case PdfClass::kScanned: return "scanned";
    case PdfClass::kImageBased: return "image-based";
    case PdfClass::kMixed: return "mixed";
    default: return "unknown";
  }
}

Warning cv_route_warning(const PdfClassification& classification,
                         const PdfRouteDecision& route, bool forced) {
  return Warning(
      docv1::WARNING_CODE_ROUTED_TO_CV,
      "pdf inspector classified the document as " +
          std::string(pdf_class_name(classification.pdf_class)) +
          (classification.encoding_issues
               ? " with encoding issues in the text layer, so its extraction was not taken"
               : "") +
          (classification.empty_body
               ? "; its extraction carried no body text, so it was not taken"
               : "") +
          (!classification.ocr_recommended ? ""
           : route.force_ocr
               ? "; it recommended OCR over the text layer, so its extraction was not taken"
           : route.ocr_requested
               ? "; it recommended OCR for the scanned pages it named"
               : "; it recommended OCR for the scanned pages it named, and the other pages "
                 "keep their text layers") +
          (route.ocr_requested
               ? "; the request asked for recognition on every page in place of the embedded layer"
           : forced ? "; recognition was forced on every page in place of the embedded layer"
           : route.ocr_pages.empty()
               ? "; the CV path's own per-page heuristic decided recognition"
               : "; recognition restricted to the " + std::to_string(route.ocr_pages.size()) +
                     " page(s) needing OCR"));
}

Warning pdf_fallback_warning(const std::string& error) {
  return Warning(docv1::WARNING_CODE_COLLECTOR_FALLBACK,
                 "pdf collector failed (" + error + "); fell back to the in-process CV path");
}

bool pdf_page_is_clean(bool needs_ocr, bool encoding_issues, const std::string& markdown) {
  return !needs_ocr && !encoding_issues && !blank(markdown);
}

PdfRouteDecision route_pdf_by_classification(const PdfClassification& classification) {
  PdfRouteDecision decision;
  decision.distrusted_layers = classification.encoding_pages;
  decision.layers_to_check = classification.readable_encoding_pages;
  // Encoding issues with a named page put every page's layer in doubt, and
  // the pages whose words read as language are checked before recognition
  // replaces them: one bad glyph does not cost the exact text of the rest.
  // Encoding issues on pages nobody names make the embedded layer
  // untrustworthy for every class, and a detection that recommends OCR judged recognition the
  // better reading of the whole document; either way the CV run recognizes
  // all pages rather than reading the layer. Except a MIXED document that
  // names its pages and recommends OCR for its scanned pages and nothing
  // else: detection recommends OCR for every MIXED document, and when its
  // only reason is the scans it names, widening it would recognize
  // born-digital pages in place of their exact layer and put OCR misreads
  // into them. A text page over a page-sized image (a form whose labels
  // are pixels), a scan's OCR layer, a dense layout, a reason this build
  // cannot name, or no reason at all (an inspector older than the field)
  // keeps the recommendation on every page.
  const bool recommendation_names_its_pages =
      !classification.pages_needing_ocr.empty() && recommends_only_named_scans(classification);
  decision.force_ocr = (classification.encoding_issues && classification.encoding_pages.empty()) ||
                       (classification.ocr_recommended && !recommendation_names_its_pages);
  switch (classification.pdf_class) {
    case PdfClass::kTextBased:
      // The whole text layer is usable: the collector's own Document is the
      // parse result and the CV pipeline never runs for this document. A
      // text-based document that still names OCR pages is not the fast
      // path; its named pages route to recognition like any other
      // classification's. Neither is one whose trailer flagged encoding
      // issues: the wire contract says that text layer is untrustworthy
      // however confident the classification, and when no pages are named
      // the CV path's own heuristic decides recognition (custom-encoded
      // vector fonts routinely classify TEXT_BASED at full confidence while
      // extracting mojibake or nothing).
      // Nor is one whose fold carried no body at all: a searchable scan
      // (a page image behind an invisible OCR layer) classifies TEXT_BASED
      // and extracts nothing, and an empty Document is not a parse.
      // Nor is one the detection recommended OCR for: the newspaper case
      // names no page, because every page has a usable layer and reading
      // it in order is the hard part.
      decision.fast_path = classification.pages_needing_ocr.empty() &&
                           !classification.encoding_issues && !classification.empty_body &&
                           !classification.ocr_recommended;
      decision.ocr_pages = classification.pages_needing_ocr;
      break;
    case PdfClass::kScanned:
    case PdfClass::kImageBased:
    case PdfClass::kMixed:
      decision.ocr_pages = classification.pages_needing_ocr;
      break;
    case PdfClass::kUnknown:
      // No routing answer (a failed or pre-info stream): leave the CV
      // path's own heuristic in charge.
      break;
  }
  return decision;
}

PdfRouteDecision route_pdf_for_request(const PdfClassification& classification,
                                       const PdfRouteRequest& request) {
  PdfRouteDecision decision = route_pdf_by_classification(classification);
  if (request.needs_layout_items || request.forces_ocr) decision.fast_path = false;
  decision.ocr_requested = request.forces_ocr;
  return decision;
}

PdfParseResult collect_pdf(const std::shared_ptr<grpc::Channel>& channel,
                           const std::string& bytes,
                           CollectorDeadline inbound_deadline,
                           std::optional<std::pair<int, int>> page_range,
                           CollectorCancelled cancelled, PdfPageSink page_sink,
                           PdfInfoSink info_sink) {
  PdfParseResult result;
  if (channel == nullptr) {
    result.outcome.error = "pdf collector is not configured (GRPARSE_PDF_TARGET)";
    result.outcome.code = grpc::StatusCode::FAILED_PRECONDITION;
    return result;
  }
  auto stub = pdfv1::PdfParseService::NewStub(channel);
  grpc::ClientContext context;
  context.set_deadline(capped_collector_deadline(inbound_deadline, kDeadline));
  const CancelWatch watch(context, std::move(cancelled));
  auto stream = stub->ParsePdf(&context);

  pdfv1::ParsePdfRequest request;
  // Mode stays absent, which the wire defines as FULL: the routing decision
  // needs only the info event, but a text-based document's fast path needs
  // the fold, and the fold is built from the page stream.
  request.mutable_options()->set_emit_document(true);
  // The Document has the links only on its own words. A route that reads the
  // words anew needs the rectangles.
  request.mutable_options()->set_emit_metadata(true);
  // With a sink, the fold also comes page by page, so the fast path can
  // stream instead of waiting for the whole Document.
  const bool streaming = static_cast<bool>(page_sink);
  if (streaming) request.mutable_options()->set_emit_page_documents(true);
  // Docling page_range → collector options first_page/last_page, a
  // 1-indexed inclusive span that costs two numbers however long it is.
  // Docling spells "to the end" as (start, sys.maxsize), which reaches this
  // wire as INT32_MAX: an absent last_page already means the last page, and
  // so does any value past it, so the sentinel is left out. A span from
  // page 1 to the end is the whole document, which the wire spells as no
  // selection at all.
  if (page_range.has_value()) {
    const int first = std::max(page_range->first, 1);
    if (first > 1) request.mutable_options()->set_first_page(static_cast<uint32_t>(first));
    if (page_range->second < std::numeric_limits<int>::max()) {
      request.mutable_options()->set_last_page(
          static_cast<uint32_t>(std::max(page_range->second, first)));
    }
  }
  ConcurrentUpload upload(
      context, *stream, request, bytes, /*always_send_chunk=*/false,
      [&bytes](pdfv1::ParsePdfRequest& frame, size_t offset, size_t length, bool /*last*/) {
        frame.set_chunk(bytes.data() + offset, length);
      });

  bool trailer_seen = false;
  bool document_seen = false;
  uint32_t page_count = 0;
  std::set<int> ocr_pages;
  EncodingVerdicts encoding;
  // Pages whose markdown came back empty; whether that means "scanned"
  // needs the fold's pictures and the trailer's invisible-text flag, which
  // arrive after the pages.
  std::vector<uint32_t> empty_pages;
  // The streaming state: whether the info event left the fast path open,
  // whether every page so far went to the sink, and the verdict on the page
  // whose slice comes next (its page event precedes it).
  bool fast_path_open = false;
  bool run_open = false;
  std::optional<std::pair<uint32_t, bool>> pending_page;
  std::optional<std::string> invalid_slice_error;
  // What the info event said, until the sink has it together with the links.
  std::optional<PdfClassification> info_only;
  const auto hand_over_info = [&](const pdfv1::PdfMetadata& metadata) {
    if (!info_only.has_value()) return;
    info_sink(*info_only, catalog_of_pages(result.links, metadata));
    info_only.reset();
  };
  pdfv1::ParsePdfResponse event;
  while (stream->Read(&event)) {
    if (event.has_metadata()) result.links = links_of(event.metadata());
    hand_over_info(event.metadata());
    if (event.has_info()) {
      const pdfv1::PdfInfo& info = event.info();
      switch (info.pdf_type()) {
        case pdfv1::PDF_TYPE_TEXT_BASED:
          result.classification.pdf_class = PdfClass::kTextBased;
          break;
        case pdfv1::PDF_TYPE_SCANNED:
          result.classification.pdf_class = PdfClass::kScanned;
          break;
        case pdfv1::PDF_TYPE_IMAGE_BASED:
          result.classification.pdf_class = PdfClass::kImageBased;
          break;
        case pdfv1::PDF_TYPE_MIXED:
          result.classification.pdf_class = PdfClass::kMixed;
          break;
        default:
          break;
      }
      page_count = info.page_count();
      result.classification.ocr_recommended = info.ocr_recommended();
      for (const int reason : info.ocr_recommendation_reasons()) {
        result.classification.ocr_recommendation_reasons.push_back(
            ocr_recommendation_reason(static_cast<pdfv1::OcrRecommendationReason>(reason)));
      }
      for (const uint32_t page : info.pages_needing_ocr()) {
        add_ocr_page(page, &ocr_pages);
        encoding.needs_ocr_otherwise(page);
      }
      // The same document-wide conditions route_pdf_by_classification
      // reads off the info event; anything the pages or the trailer add is
      // judged page by page below.
      fast_path_open = streaming && result.classification.pdf_class == PdfClass::kTextBased &&
                       !result.classification.ocr_recommended && ocr_pages.empty();
      run_open = fast_path_open;
      if (info_sink) {
        info_only = result.classification;
        info_only->pages_needing_ocr.assign(ocr_pages.begin(), ocr_pages.end());
      }
    } else if (event.has_page()) {
      // The pass that decoded the page can convict it where the sampling
      // detection on info did not look.
      if (event.page().needs_ocr()) add_ocr_page(event.page().page_no(), &ocr_pages);
      encoding.judge(event.page());
      if (blank(event.page().markdown())) empty_pages.push_back(event.page().page_no());
      if (streaming) {
        pending_page.emplace(event.page().page_no(),
                             pdf_page_is_clean(event.page().needs_ocr(),
                                               event.page().encoding_issues(),
                                               event.page().markdown()));
      }
    } else if (event.has_page_document()) {
      // A page's slice is final the moment it arrives; whether it may go out
      // now is the page's own verdict and the run before it. A blank page
      // ends the run because the trailer can still send it to recognition
      // (a picture on it, or invisible text anywhere), and an unclean one
      // ends it because recognition is where it is going.
      const uint32_t page_no = event.page_document().page_no();
      const bool clean = pending_page.has_value() && pending_page->first == page_no &&
                         pending_page->second;
      pending_page.reset();
      std::optional<std::string> error = table_cell_offset_error(event.page_document().document());
      if (!error.has_value()) {
        error = track_validation_error(event.page_document().document());
      }
      if (!error.has_value()) error = table_grid_shape_error(event.page_document().document());
      if (error.has_value()) {
        if (!invalid_slice_error.has_value()) {
          invalid_slice_error = "page_document[" + std::to_string(page_no) + "]." +
                                std::move(*error);
        }
        fast_path_open = false;
        run_open = false;
        result.held_pages.clear();
      } else if (fast_path_open && page_no >= 1 &&
                 page_no <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        PdfPageSlice slice{static_cast<int>(page_no),
                           static_cast<int>(std::min<uint32_t>(
                               page_count, static_cast<uint32_t>(std::numeric_limits<int>::max()))),
                           std::move(*event.mutable_page_document()->mutable_document())};
        if (run_open && clean) {
          if (page_sink(std::move(slice))) {
            ++result.streamed_pages;
          } else {
            run_open = false;
          }
        } else {
          run_open = false;
          result.held_pages.push_back(std::move(slice));
        }
      }
    } else if (event.has_document()) {
      result.outcome.document = std::move(*event.mutable_document());
      document_seen = true;
    } else if (event.has_status()) {
      for (const auto& warning : event.status().warnings()) {
        result.outcome.warnings.push_back(
            pdfv1::ParseWarningCode_Name(warning.code()) + ": " + warning.message());
      }
      if (event.status().has_encoding_issues()) {
        // The text layer decoded to mojibake somewhere; whatever the
        // classification said, the folded text is not fully trustworthy.
        // The flag rides the classification too so the routing can refuse
        // the fast path for it.
        result.classification.encoding_issues = true;
        result.outcome.warnings.push_back(
            "encoding issues detected in the text layer; extracted text may be untrustworthy");
      }
      for (const auto& reasons : event.status().extraction_ocr_reasons()) {
        add_ocr_page(reasons.page(), &ocr_pages);
        for (const int reason : reasons.reasons()) {
          if (reason != pdfv1::OCR_REASON_SUSPECTED_GARBLED) encoding.needs_ocr_otherwise(reasons.page());
        }
      }
      result.classification.invisible_text = event.status().has_invisible_text();
      trailer_seen = true;
    }
    event.Clear();
  }
  hand_over_info({});
  upload.join();
  if (!empty_pages.empty()) {
    // An empty page is a scan the detection missed when it drew a picture,
    // or when the document drew invisible text: the page image with its
    // OCR layer held out of the markdown. A blank page that is neither
    // stays a blank page.
    std::set<int> pictured;
    for (const auto& picture : result.outcome.document.pictures()) {
      for (const auto& prov : picture.prov()) pictured.insert(prov.page_no());
    }
    for (const uint32_t page : empty_pages) {
      if (result.classification.invisible_text ||
          (page <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
           pictured.contains(static_cast<int>(page)))) {
        add_ocr_page(page, &ocr_pages);
      }
    }
  }
  encoding.settle(&ocr_pages, &result.classification);
  result.classification.pages_needing_ocr.assign(ocr_pages.begin(), ocr_pages.end());
  result.classification.empty_body =
      document_seen && page_count > 0 && !has_body_content(result.outcome.document);
  if (result.classification.invisible_text) {
    result.outcome.warnings.push_back(
        "the text layer drew invisible text (an OCR layer behind a scan, or hidden text), "
        "which the extraction leaves out");
  }
  result.outcome = finish_outcome("pdf", stream->Finish(), trailer_seen, document_seen,
                                  std::move(result.outcome));
  // A backend table whose grid rows fall short of num_cols is refused, not
  // passed on: the parse degrades to the CV path with the reason named.
  if (result.outcome.success) {
    if (auto malformed = table_grid_shape_error(result.outcome.document)) {
      result.outcome.success = false;
      result.outcome.code = grpc::StatusCode::INVALID_ARGUMENT;
      result.outcome.error = "collector returned a malformed table: " + std::move(*malformed);
    }
  }
  if (result.outcome.success && invalid_slice_error.has_value()) {
    result.outcome.success = false;
    result.outcome.code = grpc::StatusCode::INVALID_ARGUMENT;
    result.outcome.error =
        "collector returned an invalid TableCell: " + std::move(*invalid_slice_error);
  }
  return result;
}

CollectorOutcome collect_pdf_document(const std::shared_ptr<grpc::Channel>& channel,
                                      const std::string& bytes,
                                      CollectorDeadline inbound_deadline,
                                      CollectorCancelled cancelled) {
  PdfParseResult parsed =
      collect_pdf(channel, bytes, inbound_deadline, std::nullopt, std::move(cancelled));
  reject_invalid_table_cells(&parsed.outcome);
  reject_invalid_tracks(&parsed.outcome);
  return std::move(parsed.outcome);
}
}  // namespace grparse
