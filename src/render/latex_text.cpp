#include "latex_text.h"

#include <string_view>

#include "renderer_base.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse::render {

std::string escape_latex(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '\\': out.append("\\textbackslash{}"); break;
      case '{': out.append("\\{"); break;
      case '}': out.append("\\}"); break;
      case '#': out.append("\\#"); break;
      case '$': out.append("\\$"); break;
      case '%': out.append("\\%"); break;
      case '&': out.append("\\&"); break;
      case '_': out.append("\\_"); break;
      case '~': out.append("\\textasciitilde{}"); break;
      case '^': out.append("\\textasciicircum{}"); break;
      default: out.push_back(c);
    }
  }
  return out;
}

std::string post_process(const std::string& text, const docv1::Formatting* formatting,
                         const std::string* hyperlink) {
  std::string out = escape_latex(text);
  if (formatting != nullptr) {
    if (formatting->bold()) out = "\\textbf{" + out + "}";
    if (formatting->italic()) out = "\\textit{" + out + "}";
    if (formatting->underline()) out = "\\underline{" + out + "}";
    if (formatting->strikethrough()) out = "\\sout{" + out + "}";
    if (formatting->script() == docv1::SCRIPT_SUB) {
      out = "$_{" + out + "}$";
    } else if (formatting->script() == docv1::SCRIPT_SUPER) {
      out = "$^{" + out + "}$";
    }
  }
  if (hyperlink != nullptr) {
    // The model layer parses the hyperlink into a URL type whose serializer
    // normalizes it; the escape is the reference's own for the URL argument.
    // An unsafe scheme keeps only the text (docling-core #920).
    const std::string uri = normalized_uri(*hyperlink);
    if (is_safe_hyperlink(uri)) out = "\\href{" + escape_latex(uri) + "}{" + out + "}";
  }
  return out;
}

void label_item(const docv1::BaseTextItem& item, bool always, ItemCount* count, std::string* part) {
  constexpr std::string_view kItem = "\\item ";
  if (item.item_case() != docv1::BaseTextItem::kListItem || !part->starts_with(kItem)) return;
  const std::string& marker = item.list_item().marker();
  const int number = printed_number(item).value_or(count->number);
  const bool counted = marker.empty() || (!always && printed_number(item) == count->number);
  if (counted && count->latex == count->number) {
    ++count->latex;
  } else {
    const std::string label = marker.empty() ? std::to_string(number) + "." : marker;
    part->replace(0, kItem.size(), "\\item[{" + escape_latex(label) + "}] ");
  }
  count->number = number + 1;
}

}  // namespace grparse::render
