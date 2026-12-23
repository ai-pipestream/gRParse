#include "grparse/office_fold/latex_scripts.h"

#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

bool has_open_script(std::string_view latex, char kind) {
  int depth = 0;
  for (size_t i = 0; i < latex.size(); i++) {
    if (latex[i] == '\\') {
      i++;
    } else if (latex[i] == '{') {
      depth++;
    } else if (latex[i] == '}') {
      depth--;
    } else if (depth == 0 && latex[i] == kind) {
      return true;
    }
  }
  return false;
}

std::string script_base(const std::string& base, bool subscript,
                        bool superscript) {
  const std::string trimmed = tidy_latex(base);
  const bool group = trimmed.contains("\\frac") || trimmed.contains("\\sqrt") ||
                     trimmed.contains("\\genfrac") ||
                     (subscript && has_open_script(trimmed, '_')) ||
                     (superscript && has_open_script(trimmed, '^'));
  return group ? "{" + trimmed + "}" : trimmed;
}

std::string fence(std::string_view utf8) {
  const std::string spelled = tidy_latex(math_text(utf8));
  if (spelled.empty()) return ".";
  // A command needs a space before the letter that may follow it.
  return spelled.starts_with('\\') && spelled.size() > 2 ? spelled + " "
                                                          : spelled;
}

std::string stacked_rows(const std::string& rows, bool several) {
  return several ? "\\begin{aligned}" + rows + "\\end{aligned}" : rows;
}

}  // namespace grparse::office_fold
