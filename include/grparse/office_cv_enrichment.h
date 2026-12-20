#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/figure_classifier.h"
#include "grparse/host_memory_gate.h"
#include "grparse/layout_engine.h"
#include "grparse/page_scheduler.h"
#include "grparse/warning.h"

namespace grparse {

// The CV engines the office collector may run over LibreOffice page renders.
// All optional: a null detector disables enrichment entirely, a null
// classifier skips classification (and class-triggered barcode decoding
// never fires without it).  The pools behind these pointers are shared with
// the scheduler's inference stage and are thread-safe.
struct OfficeCvEnrichment {
  RegionDetector* detector = nullptr;
  FigureClassifierBase* classifier = nullptr;
  PageScheduler::BarcodeMode barcode_mode = PageScheduler::BarcodeMode::kOff;
  // Page renders held as pixels at once, per document
  // (GRPARSE_OFFICE_PAGE_WINDOW).
  size_t page_window = 8;
  // The scheduler's gate: each window of pages waits there for host memory
  // as one page of a PDF does. Null waits for nothing.
  HostMemoryGate* host_memory = nullptr;
};

struct OfficeCvReport {
  // Figures the detector found and the document now carries.
  int pictures_added = 0;
  // Detections dropped because a picture already there (the office core's
  // own, or an earlier detection on the page) covers the same place, or
  // because one of the document's own tables fills most of the box.
  int pictures_deduplicated = 0;
  // Of those, the ones placed in the body at their provenance position
  // (the rest sit at the end of the body in a stable order).
  int pictures_anchored = 0;
  // Pages that carry a render the engines could not read (not an inline
  // PNG, not base64, over the pixel cap, or not decodable) or could not use
  // (the page states no size to convert a box into): no figure was looked
  // for on them. A page with no render at all is not counted; there was
  // nothing to read.
  int pages_unreadable = 0;
  // One WARNING_CODE_PAGE_RENDER_UNREADABLE per such page, naming it, in
  // page order.
  std::vector<Warning> warnings;
  // True when the wait for host memory ended because the call was cancelled
  // or the server is shutting down. The remaining pages were not searched,
  // so the document is not complete and must not be answered.
  bool stopped = false;
};

// Runs layout detection, figure classification, and barcode decoding over a
// mapped office document's page images (the renders the LibreOffice
// collector stores on each PageItem, as bytes in ImageRef.data) and adds the detected figures as
// source-tagged PictureItem entries, boxes converted from render pixels into
// the document's page coordinate space (twips).  Native office text and
// tables are exact already, so this adds only what the office core cannot
// see: where the figures are, what they depict, and any barcode payloads.
// Pages run in page order and each page's figures in (top, left) order, so
// the pictures arena is the same run to run; a detection that lands where
// the document already has a picture (the office core's own drawing, or an
// earlier detection) is dropped rather than doubled; every figure kept is
// then placed in the body at its provenance position
// (document_reading_order.h) rather than appended. A page without a render
// is skipped; so is a page whose render cannot be read, and that one is
// reported (OfficeCvReport::warnings), because its figures are missing from
// the document for a reason the caller cannot see otherwise.
//
// Only page_window renders are decoded at a time. Throws HostMemoryExhausted
// when no memory came back for the next ones: figures are never left out for
// want of memory.
OfficeCvReport enrich_office_document(const OfficeCvEnrichment& enrichment,
                                      ai::pipestream::document::v1::Document* document,
                                      const std::function<bool()>& cancelled = {});

// Process-wide totals of the figures this leg added and anchored since
// startup, beside the repair totals in the metrics exposition.
struct OfficeCvTotals {
  uint64_t pictures_added = 0;
  uint64_t pictures_anchored = 0;
};

OfficeCvTotals office_cv_totals();

}  // namespace grparse
