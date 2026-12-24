// The packages the formulas of a LaTeX export need beyond the reference's
// default list. Not part of the public API; include/grparse/document_render.h
// stays the only public surface.
#ifndef GRPARSE_RENDER_LATEX_PACKAGES_H
#define GRPARSE_RENDER_LATEX_PACKAGES_H

#include <cstddef>
#include <set>
#include <string>
#include <string_view>

namespace grparse::render {

// Collects the commands, the environments and the characters no command stands
// for of the formulas an export writes.
// A document whose formulas get by with the default list adds no line.
class LatexPackages {
 public:
  // Notes what the math source of one formula uses.
  void add_formula(std::string_view latex);

  // The preamble lines, each with its line end; empty when nothing is needed.
  std::string preamble() const;

 private:
  void add_command(std::string_view name);

  bool amsmath_ = false;
  bool amssymb_ = false;
  bool cancel_ = false;
  bool surface_integral_ = false;
  bool volume_integral_ = false;
  // The characters to define, by their place in the table of them.
  std::set<std::size_t> drawn_;
};

}  // namespace grparse::render

#endif
