#include "latex_text.h"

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

std::string join(const std::vector<std::string>& parts, std::string_view sep) {
  std::string out;
  for (const auto& part : parts) {
    if (part.empty()) continue;
    if (!out.empty()) out.append(sep);
    out.append(part);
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

void label_item(const docv1::BaseTextItem& item, bool always, int* next, std::string* part) {
  constexpr std::string_view kItem = "\\item ";
  if (item.item_case() != docv1::BaseTextItem::kListItem || !part->starts_with(kItem)) return;
  const std::string& marker = item.list_item().marker();
  if (marker.empty() || (!always && printed_number(item) == *next)) {
    ++*next;
    return;
  }
  part->replace(0, kItem.size(), "\\item[{" + escape_latex(marker) + "}] ");
}

}  // namespace grparse::render
