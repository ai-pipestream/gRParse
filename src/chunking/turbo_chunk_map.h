#pragma once

// A turboembed server's chunks as gRParse chunks: the chunk layer and the
// source-item layer of its typed answer, read against the Document the
// answer was computed from. Internal seam of the chunking module: the
// turboembed chunk engine (src/embeddings/turboembed_chunker.h) is the
// caller and holds the transport; nothing here dials anything.
//
// The answer must be in UTF-8 byte offsets over its own text
// (TypedDocumentResult.raw_text), which is that server's serialization of
// the document. Each level-0 row of turbo:chunks becomes one chunk:
//
//   text           the answer's text over the row's span
//   num_tokens     the row's model_tokens: the served model's count of that
//                  text, special tokens included
//   over_budget    the row's own mark
//   doc_items      the self_refs of the turbo:source-items rows the span
//                  overlaps, in order, each once
//   headings       the heading trail in force where the chunk starts, as
//                  the hierarchical walk keeps it. A heading the chunk
//                  begins with is in its text and not here, and neither are
//                  the headings it takes the place of.
//   captions       the caption texts of the tables and pictures among the
//                  doc_items
//   pages, confidence, language, text source
//                  folded over the doc_items as for the built-in chunkers
//   offsets        the span of the chunk's text items in the document's own
//                  text stream. A chunk that starts or ends inside a text
//                  item gets the exact position when that server's text of
//                  the item is the document's (leading or trailing blanks
//                  apart), and no offsets when it is not.
//
// A chunk that covers no body item is left out, as the built-in chunkers
// chunk the body layer only: furniture (page headers and footers, which
// that server lays down after the body) and items of any other layer the
// Document names. So is a chunk that covers no item at all: it is made of
// the marks that server lays between items and holds no text of the
// Document (the rows of a table whose cells are empty, "| | |").
//
// `omissions`, unless null, gets the body-layer text items with text and the
// body-layer tables that no chunk covers, as items_not_serialized, and stays
// untouched when there are none.

#include <vector>

#include <grpcpp/support/status.h>

#include "chunk_proto.h"
#include "chunker.h"
#include "turbo_typed_annotations.pb.h"
#include "work_chunk.h"

namespace grparse::chunking {

struct TurboChunks {
  std::vector<WorkChunk> work;
  // One for each chunk of `work`.
  std::vector<CountedChunk> counted;
};

// OK with `out` filled. FAILED_PRECONDITION when the answer has chunks and
// no turbo:source-items layer (a server from before it names the items of a
// Document), INTERNAL naming what is wrong with an answer that cannot be
// read: offsets in another unit, a layer that did not run, a span outside
// the text or inside a character, rows out of order, an item with no
// reference. `out` is untouched then.
grpc::Status map_turbo_chunks(const turbo::result::v1::TypedDocumentResult& answer,
                              const ai::pipestream::document::v1::Document& document,
                              const OffsetTable& offsets, const ChunkOptions& options,
                              TurboChunks* out,
                              ai::pipestream::parse::v1::RenderOmissions* omissions);

}  // namespace grparse::chunking
