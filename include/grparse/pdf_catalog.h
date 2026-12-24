#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/collector_cancel.h"
#include "grparse/warning.h"

namespace grparse {

// A text of a page as the pdf inspector reads it. Its box is in the page space
// whose size PdfPageCatalog::size states, whichever origin the box names.
struct PdfPageText {
  std::string text;
  ai::pipestream::document::v1::BoundingBox bbox;
};

// The words a link is on: the code points `start` to `end` of a text of
// PdfPageCatalog::texts.
struct PdfLinkWords {
  size_t text = 0;
  size_t start = 0;
  size_t end = 0;
};

// One link of a page, on words or, when those are not known, over a box.
// Exactly one of `uri` and `dest_page_no` is set: an external URI, or a
// one-based destination page.
struct PdfHyperlinkRegion {
  int page_no = 0;
  // In the page space of PdfPageText's boxes. Unset when the words are known.
  ai::pipestream::document::v1::BoundingBox bbox;
  std::optional<PdfLinkWords> words;
  std::string uri;
  int dest_page_no = 0;
};

// Per-page catalog fields the CV path cannot read from pixels.
struct PdfPageCatalog {
  int page_no = 0;
  std::optional<std::string> page_label;
  std::optional<ai::pipestream::document::v1::Size> media_size;
  std::optional<double> user_unit;
  // Display size the catalog measured in, used to scale boxes onto a CV
  // page whose size is in another unit (raster pixels).
  std::optional<ai::pipestream::document::v1::Size> size;
  // The page's texts in reading order, when some of their words are links.
  // Every page of a stream gets a copy of the catalog, so they are shared.
  std::shared_ptr<const std::vector<PdfPageText>> texts;
};

// Outline, attachments, anchors, DocumentMeta, page labels and hyperlink
// regions of one PDF, in the typed Document homes.
struct PdfCatalog {
  std::optional<ai::pipestream::document::v1::DocumentMeta> source_meta;
  std::vector<ai::pipestream::document::v1::OutlineEntry> outline;
  std::vector<ai::pipestream::document::v1::SubDocumentRef> attachments;
  std::vector<ai::pipestream::document::v1::NamedAnchor> anchors;
  std::map<int, PdfPageCatalog> pages;
  std::vector<PdfHyperlinkRegion> hyperlinks;
};

// The catalog a pdf-inspector Document already folded.
PdfCatalog catalog_from_inspector_document(
    const ai::pipestream::document::v1::Document& inspector);

// Maps backend catalog families onto PdfCatalog. Hyperlink boxes are in
// the contract's page space and are placed into the rendered top-left
// frame with PdfPageFrame. `pages` is the Parse header inventory.
PdfCatalog catalog_from_backend_families(
    const ai::protomolt::parse::pdf::v1::DocMeta* doc_meta,
    const ai::protomolt::parse::pdf::v1::EncryptionInfo* encryption,
    const google::protobuf::RepeatedPtrField<ai::protomolt::parse::pdf::v1::OutlineNode>&
        outline,
    const std::vector<ai::protomolt::parse::pdf::v1::AttachmentMeta>& attachments,
    const std::map<uint32_t, ai::protomolt::parse::pdf::v1::PageInfo>& pages,
    const std::map<uint32_t, std::vector<ai::protomolt::parse::pdf::v1::Hyperlink>>&
        hyperlinks);

// Copies catalog fields from `from` onto `to` without clobbering CV-derived
// page size, image, page_no or quality. DocumentMeta fills unset fields
// only. Outline, attachments and anchors copy when `to` has none.
void lend_pdf_catalog(const ai::pipestream::document::v1::Document& from,
                      ai::pipestream::document::v1::Document* to);

// Applies `catalog` onto a CV Document: fill-if-empty for outline,
// attachments, anchors and DocumentMeta fields; page_label / media_size /
// user_unit when unset; hyperlinks onto InlineSpan and pictures.
//
// A link whose words are known goes on the same words of the page, in a text
// or a table cell. They are the same when their letters and digits are, when
// they stand in the same place, and when at least twelve letters agree, those
// around the words included, or as many as their texts have. Where the page
// has such words more than once, the link goes where most agrees around them.
// It stays off the page when its words were misread or are in code, when two
// places agree equally well, and when the words found are more like others
// that the inspector read. Any other link goes on each line and picture whose
// middle its box covers.
void apply_pdf_catalog(const PdfCatalog& catalog,
                       ai::pipestream::document::v1::Document* document);

// The same page fields and hyperlink join, on one streamed PageData.
void apply_pdf_catalog_to_page(const PdfCatalog& catalog,
                               ai::pipestream::parse::v1::PageData* page);

// One Parse call for HYPERLINKS, OUTLINE, DOC_METADATA, ATTACHMENTS and
// ENCRYPTION_INFO, with the same content-addressed handshake the form-field
// read uses. Never throws.
struct PdfCatalogFetch {
  bool ok = false;
  std::string error;
  bool timed_out = false;
  std::string engine;
  PdfCatalog catalog;
};

PdfCatalogFetch fetch_pdf_catalog(const std::string& bytes, const std::string& target,
                                  std::chrono::system_clock::time_point deadline,
                                  const std::string& precomputed_sha256 = {},
                                  CollectorCancelled cancelled = {});

// Asks the configured backends in order (first that answers wins) and
// applies the catalog onto `document`. No-op when GRPARSE_PDF_BACKEND is
// unset. Never throws.
std::vector<Warning> apply_pdf_catalog_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    ai::pipestream::document::v1::Document* document,
    const std::string& precomputed_sha256 = {}, CollectorCancelled cancelled = {});

// Fetch without applying, for the stream post leg.
struct PdfCatalogAnswer {
  bool answered = false;
  PdfCatalog catalog;
  std::vector<Warning> warnings;
};

PdfCatalogAnswer fetch_pdf_catalog_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    const std::string& precomputed_sha256 = {}, CollectorCancelled cancelled = {});

bool pdf_catalog_backend_configured();

}  // namespace grparse
