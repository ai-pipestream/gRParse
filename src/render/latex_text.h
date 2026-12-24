// The text pieces of the LaTeX export: escapes, looks, and the labels of list
// items. Not part of the public API; include/grparse/document_render.h stays
// the only public surface.
#ifndef GRPARSE_RENDER_LATEX_TEXT_H
#define GRPARSE_RENDER_LATEX_TEXT_H

#include <string>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::render {

// docling's _escape_latex verbatim: a per-character map. Never applied inside
// math or verbatim contexts, exactly like the reference.
std::string escape_latex(const std::string& text);

// The reference's post_process: escape first, then the formatting wrappers
// (bold innermost, the scripts outermost), then the hyperlink.
std::string post_process(const std::string& text, const ai::pipestream::document::v1::Formatting* formatting,
                         const std::string* hyperlink);

// The number the next item of a list has, and the one LaTeX gives it: an item
// with a label of its own does not move the count of LaTeX on.
struct ItemCount {
  int number = 1;
  int latex = 1;
};

// Writes an item's own label where counting on would print another one, as
// it always does in a list under another: "(a)" for the first item.
void label_item(const ai::pipestream::document::v1::BaseTextItem& item, bool always, ItemCount* count, std::string* part);

}  // namespace grparse::render

#endif
