#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/collector_cancel.h"
#include "grparse/warning.h"

namespace grparse {

// One link annotation of a page: its rectangle and where it leads. Exactly one
// of `uri` and `dest_page_no` is set: an external URI, or a one-based
// destination page.
struct PdfHyperlinkRegion {
  int page_no = 0;
  // In the page space whose size PdfPageCatalog::size states, whichever origin
  // the box names.
  ai::pipestream::document::v1::BoundingBox bbox;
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

// The catalog a pdf-inspector Document already folded, with the links of the
// file as the inspector lists them (PdfParseResult::links). The Document has
// them only on its own words.
PdfCatalog catalog_from_inspector_document(
    const ai::pipestream::document::v1::Document& inspector,
    std::vector<PdfHyperlinkRegion> links);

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
                      std::vector<PdfHyperlinkRegion> links,
                      ai::pipestream::document::v1::Document* to);

// Applies `catalog` onto a CV Document: fill-if-empty for outline,
// attachments, anchors and DocumentMeta fields; page_label / media_size /
// user_unit when unset; hyperlinks onto InlineSpan and pictures.
//
// A link goes on what its rectangle is over: the words, numbers and signs of a
// text and the pictures whose middle it covers. Under several links it is the
// smallest that counts, and of two in one place the later one in the file.
// Words side by side with one target have one span, and a text that leads to
// one address as a whole says so itself. A cell of a table has a link when it is
// one line of print, when it is one word with a link on each of its lines, or
// when the rectangle goes around all its lines: one that is lower than the cell
// has to lie near its middle. The copies of a cell in the grid have its links.
// What is linked already stays as it is, and code has no place for a link.
//
// A page that was turned to be read has its links and its sheet turned as well.
void apply_pdf_catalog(const PdfCatalog& catalog,
                       ai::pipestream::document::v1::Document* document);

// The same page fields and hyperlink join, on one streamed PageData.
void apply_pdf_catalog_to_page(const PdfCatalog& catalog,
                               ai::pipestream::parse::v1::PageData* page);

// Whether `catalog` states something of the pages `first` to `last` that
// recognition cannot read off them and `known` does not state: a page's label,
// its MediaBox size, its user unit, or a link. Links are told apart by their
// page and by where they lead, for two readers of a file seldom give one the
// same rectangle; so two that lead to one place are more than one that does.
bool adds_to_pages(const PdfCatalog& catalog, const PdfCatalog& known, int first, int last);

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
