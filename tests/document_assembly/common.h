#pragma once

// The recognized lines the assembly cases are made of.

#include <string>
#include <utility>

#include "grparse/ocr_types.h"
#include "support/check.h"

namespace document_assembly_test {

using grparse_test::require;

inline grparse::OcrLine line(std::string text, int top) {
  return grparse::OcrLine{std::move(text), {{10, top}, {90, top}, {90, top + 10}, {10, top + 10}},
                          0.875F};
}

}  // namespace document_assembly_test

