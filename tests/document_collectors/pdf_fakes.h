#pragma once

// The pdf inspector the pdf cases dial.

#include "common.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_collectors.h"

namespace document_collectors_test {

namespace pdfv1 = ai::pipestream::pdf::v1;

// Serves the routing contract: an info event with a configurable
// classification, one page event for text-bearing documents, the folded
// document (emit_document is asserted on), and the status trailer.
class FakePdfService final : public pdfv1::PdfParseService::Service {
 public:
  FakePdfService(pdfv1::PdfType type, std::vector<uint32_t> pages_needing_ocr,
                 bool encoding_issues = false)
      : type_(type),
        pages_needing_ocr_(std::move(pages_needing_ocr)),
        encoding_issues_(encoding_issues) {}

  // Sets PdfInfo.ocr_recommended on the info event.
  void set_ocr_recommended(bool recommended) { ocr_recommended_ = recommended; }
  // Sets PdfInfo.ocr_recommendation_reasons on the info event.
  void set_ocr_recommendation_reasons(std::vector<pdfv1::OcrRecommendationReason> reasons) {
    ocr_recommendation_reasons_ = std::move(reasons);
  }

  // The link annotations of the metadata event, which goes out when a call
  // asks for it.
  void set_links(std::vector<pdfv1::LinkTarget> links) { links_ = std::move(links); }
  // The boxes of the pages, in the same event.
  void set_pages(std::vector<pdfv1::PageGeometry> pages) { pages_ = std::move(pages); }

  // Pages the last dial asked for (PdfOptions.pages). Empty means the
  // client left the field unset and the collector extracts every page.
  std::vector<uint32_t> last_pages() const { return last_pages_; }
  // The span the last dial asked for (PdfOptions.first_page/last_page);
  // nullopt where the client left that end unset.
  std::optional<uint32_t> first_page() const { return first_page_; }
  std::optional<uint32_t> last_page() const { return last_page_; }

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    bool emit_document = false;
    bool emit_metadata = false;
    std::string bytes;
    last_pages_.clear();
    first_page_.reset();
    last_page_.reset();
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
        emit_metadata = request.options().emit_metadata();
        last_pages_.assign(request.options().pages().begin(),
                           request.options().pages().end());
        if (request.options().has_first_page()) first_page_ = request.options().first_page();
        if (request.options().has_last_page()) last_page_ = request.options().last_page();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake pdf expects emit_document and bytes");
    }
    pdfv1::ParsePdfResponse event;
    auto* info = event.mutable_info();
    info->set_pdf_type(type_);
    info->set_confidence(0.95F);
    info->set_page_count(3);
    info->set_ocr_recommended(ocr_recommended_);
    for (const auto reason : ocr_recommendation_reasons_) info->add_ocr_recommendation_reasons(reason);
    for (const uint32_t page : pages_needing_ocr_) info->add_pages_needing_ocr(page);
    stream->Write(event);
    event.Clear();
    if (emit_metadata && !(links_.empty() && pages_.empty())) {
      event.mutable_metadata()->mutable_links()->Assign(links_.begin(), links_.end());
      event.mutable_metadata()->mutable_pages()->Assign(pages_.begin(), pages_.end());
      stream->Write(event);
      event.Clear();
    }
    if (type_ == pdfv1::PDF_TYPE_TEXT_BASED || type_ == pdfv1::PDF_TYPE_MIXED) {
      auto* page = event.mutable_page();
      page->set_page_no(1);
      page->set_markdown("# page one");
      stream->Write(event);
      event.Clear();
    }
    *event.mutable_document() = canned_document("pdf");
    stream->Write(event);
    event.Clear();
    auto* status = event.mutable_status();
    status->set_pages_extracted(1);
    status->set_has_encoding_issues(encoding_issues_);
    auto* warning = status->add_warnings();
    warning->set_code(pdfv1::PARSE_WARNING_CODE_PASSWORD_FALLBACK);
    warning->set_message("extracted whole-document");
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  pdfv1::PdfType type_;
  std::vector<uint32_t> pages_needing_ocr_;
  bool encoding_issues_;
  bool ocr_recommended_ = false;
  std::vector<pdfv1::OcrRecommendationReason> ocr_recommendation_reasons_;
  std::vector<pdfv1::LinkTarget> links_;
  std::vector<pdfv1::PageGeometry> pages_;
  std::vector<uint32_t> last_pages_;
  std::optional<uint32_t> first_page_;
  std::optional<uint32_t> last_page_;
};

}  // namespace document_collectors_test
