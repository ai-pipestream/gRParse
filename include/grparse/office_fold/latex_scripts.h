// The rules of LaTeX scripts, fences and rows.
#pragma once

#include <string>
#include <string_view>

namespace grparse::office_fold {

// Whether the source holds a script of this kind (_ or ^) outside any
// braces, so that a second one after it could be an error.
bool has_open_script(std::string_view latex, char kind);

// The base as something scripts can follow: in braces when a script would
// otherwise bind to a part of it or be its second one of that kind.
std::string script_base(const std::string& base, bool subscript,
                        bool superscript);

// A fence for \left and \right. An empty one is ".".
std::string fence(std::string_view utf8);

// Joins rows into an environment; a single row without a column break needs
// none.
std::string stacked_rows(const std::string& rows, bool several);

}  // namespace grparse::office_fold
