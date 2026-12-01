#ifndef GRPARSE_CHUNKING_HEADING_CONTENT_H
#define GRPARSE_CHUNKING_HEADING_CONTENT_H

#include <set>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::chunking {

// Serializes an inline run item to the Markdown-compatible text form the
// hierarchical chunker records in `headings` and inline-group chunks.
std::string inline_run_text(const ai::pipestream::document::v1::BaseTextItem& item);

// Resolves a heading's text for chunk metadata (docling-core #924 and #933):
// returns `base.text()` when non-blank; otherwise resolves a leading
// GROUP_LABEL_INLINE child (titles and section headers) or a sole text/formula/
// code child, recording any consumed child references in `*visited`.
std::string resolve_rich_heading_text(const ai::pipestream::document::v1::Document& document,
                                      const ai::pipestream::document::v1::TextItemBase& base,
                                      std::set<std::string>* visited);

// Collects body-layer text item references from an inline group into
// `*item_refs` (recursing into nested inline groups) and records non-inline
// child references in `*overflow_refs`. Marks visited groups in `*visited`.
void collect_inline_group_runs(const ai::pipestream::document::v1::Document& document,
                               const std::string& group_ref,
                               const std::set<std::string>& caption_refs,
                               std::set<std::string>* visited,
                               std::vector<std::string>* item_refs,
                               std::vector<std::string>* overflow_refs);

}  // namespace grparse::chunking

#endif
