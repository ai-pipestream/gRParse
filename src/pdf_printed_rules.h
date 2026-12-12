#pragma once

// The straight rules among a PDF page's painted paths.

#include <span>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/ocr_types.h"
#include "grparse/pdf_page_frame.h"

namespace grparse {

// The page's printed rules in the rendered page's pixel space (`scale`
// pixels per point): every horizontal or vertical straight segment of a
// stroked path, and every filled path thin enough to be a line. Paths that
// only clip, strokes too heavy to be a line, and paint the page cannot show
// (white, or fully transparent) are left out. Collinear pieces are joined.
PrintedRules pdf_printed_rules(
    std::span<const ai::protomolt::parse::pdf::v1::VectorShape> shapes, const PdfPageFrame& frame,
    double scale);

}  // namespace grparse
