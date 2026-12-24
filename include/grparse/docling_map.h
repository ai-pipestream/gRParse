// Ported from grpc-libreoffice src/docling_map.h (the canonical copy).
// Keep in sync until the protos-home work gives the mapper one home.
#ifndef GRPARSE_DOCLING_MAP_H
#define GRPARSE_DOCLING_MAP_H

#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/office_fold/anchor_index.h"
#include "grparse/office_fold/annotation_fold.h"
#include "grparse/office_fold/arena.h"
#include "grparse/office_fold/attachments.h"
#include "grparse/office_fold/chart_fold.h"
#include "grparse/office_fold/form_fold.h"
#include "grparse/office_fold/object_fold.h"
#include "grparse/office_fold/page_fold.h"
#include "grparse/office_fold/shape_fold.h"
#include "grparse/office_fold/sheet_fold.h"
#include "grparse/office_fold/writer_fold.h"
#include "grparse/warning.h"

namespace grparse {

// DoclingMapper folds a StreamPages response stream into one docling-parity
// ai.pipestream.document.v1.Document. It is the consumer-side counterpart of
// the office worker: it never touches LibreOffice, never reloads anything,
// and holds only the growing Document. Events are consumed in arrival order
// with O(1) work per event plus appends, so the worker stream stays
// single-pass and emit-as-parsed.
//
// The class itself is the event router and the end-of-stream sequence; the
// work belongs to the collaborators under grparse::office_fold. The arena
// holds the growing Document and the primitives every part fold appends
// through; one fold per plane of an office document (pages and metadata,
// Writer body, Impress and Draw shapes, Calc sheets, charts, forms,
// annotations, embedded objects) owns the pending state that plane needs,
// and the anchor index owns the character-space resolution pass.
//
// The wire is the lossless boundary; this mapper is the lossy one, and
// every loss is either carried in a typed slot or named in warnings() in
// the order it happened. The inventory, as of this header:
//
// Carried in typed fields the upstream dialect lacks (document.proto's
// extension arms): chart bubble sizes on ChartPoint.size; sheet cell values,
// formulas and number formats on CellValue and the column schema; named and
// database ranges on Document.named_ranges; shape rotation and text-frame
// chain links on ShapeMeta; provenance beyond {page, box} on the
// grid/time/byte-span arms; version-skew label and language vocabularies on
// the *_raw companion fields.
//
// Approximated, and named once per item in warnings(): series and category
// labels the chart never declared are invented (positionally, or from the
// value axis title for a lone series) because the bound table needs
// addressable names; a sheet header band decided by the labels-over-data
// rule (office_fold/sheet_header_band.h) without a declaring database range
// is called a guess; a chart that carried no data binds an empty table; an
// unknown layout region label falls back to TEXT with the raw spelling
// kept on label_raw (that one is the CV assembly path, which reports
// through its own warnings channel).
//
// Reported by the worker as typed data, and passed on typed: an item the
// office core failed part way through reading carries an ExtractionGap on
// its own event. Each gap becomes one typed warning (typed_warnings()) on
// the page and the item the fold made of the event, also when the fold made
// no item of it, and the worker's own count of them
// (RenderStatus.incomplete_items) is held against the gaps that arrived.
//
// Geometry honesty: Writer anchors and LineBox rectangles are document-
// absolute; the mapper subtracts the containing page's origin (from
// DocumentInfo.page_rects) and claims COORD_ORIGIN_TOPLEFT only when it
// did. A page whose rectangle never arrived keeps its document-absolute
// numbers with no origin claimed; warnings() names the page once. That
// honesty is scoped to the wire and the canonical JSON surface: gRParse's
// own geometry passes branch only on BOTTOMLEFT, so an originless box is
// read with the TOPLEFT convention inside this process today. Sources with
// no rectangle of their own (sheets, sheet pictures, a chart no embedded
// object placed) stamp page and grid only and name the absence; a zero-area
// box is never presented as real geometry. Draw, Impress, and Calc
// positions arrive page-local per part. All emitted doubles stay in twips;
// unit policy beyond that is the consumer's.
//
// The office wire counts comments, tracked changes, bookmarks, and field
// marks in one document-absolute character space. The mapper keeps an index
// of that space while body paragraphs stream past, and resolves every
// anchor against it once the terminal RenderStatus arrives: a comment
// back-links to the item it annotates, a tracked change and a bookmark each
// carry a FineRef into an item's own character range, and a cross-reference
// field points at the anchor it names. An anchor that falls in content the
// fold does not emit is kept without a target rather than dropped.
//
// A partial event stream (StreamOptions part selection) builds a valid
// Document from any subset; only DocumentInfo and RenderStatus are assumed.
class DoclingMapper {
 public:
  DoclingMapper();

  // Consumes one response event. Events must arrive in stream order.
  void consume(const ai::pipestream::office::v1::StreamPagesResponse& event);

  // True once the terminal RenderStatus has been consumed.
  bool finished() const { return finished_; }

  // The warnings the terminal RenderStatus carried, plus the fold's own:
  // anything the mapper had to approximate rather than map, in the order it
  // happened.
  const std::vector<std::string>& warnings() const {
    return arena_.warnings();
  }

  // The same warnings, in the same order, in the form the collector hands
  // on: a loss the worker reported as typed data (an ExtractionGap, an
  // incomplete_items count that does not add up) states its WarningCode,
  // its page and its item; one that came as words keeps
  // WARNING_CODE_UNSPECIFIED.
  const std::vector<Warning>& typed_warnings() const {
    return arena_.typed_warnings();
  }

  // The accumulated document. Structurally valid at any point in the
  // stream; complete once finished().
  const ai::pipestream::document::v1::Document& document() const {
    return arena_.document();
  }

  // Where the list items of a text document stand, for group_office_lists.
  const std::map<std::string, office_fold::ListPlace>& list_places() const { return writer_.list_places(); }

  // Moves the accumulated document out; the mapper is spent afterwards.
  ai::pipestream::document::v1::Document take() { return arena_.take(); }

 private:
  // The terminal event: the worker's own warnings, then everything that can
  // only be decided once the whole stream is in.
  void on_status(const ai::pipestream::office::v1::RenderStatus& status);

  // Declaration order is construction order, and every collaborator below
  // binds references to the ones above it.
  office_fold::AnchorIndex anchors_;
  office_fold::DocumentArena arena_;
  office_fold::AttachmentRegistry attachments_{arena_};
  office_fold::SheetFold sheets_{arena_};
  office_fold::ChartFold charts_{arena_, sheets_, attachments_};
  office_fold::ShapeFold shapes_{arena_, anchors_};
  office_fold::WriterFold writer_{arena_, anchors_, shapes_};
  office_fold::PageFold pages_{arena_};
  office_fold::FormFold forms_{arena_, anchors_};
  office_fold::AnnotationFold annotations_{arena_, anchors_};
  office_fold::ObjectFold objects_{arena_, charts_, attachments_};
  bool finished_ = false;
};

// Returns structural integrity problems of a mapped document: RefItem
// references that do not resolve to an arena item, parent links whose group
// does not list the item among its children, graph-cell item_refs pointing
// at nothing, and provenance on a page number the 1-based dialect has no
// page for. Every linked arena is walked, the four form arenas included.
// Empty means well formed.
std::vector<std::string> docling_integrity_errors(
    const ai::pipestream::document::v1::Document& document);

}  // namespace grparse

#endif
