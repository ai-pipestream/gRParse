#pragma once

#include <cstddef>
#include <vector>

#include "grparse/ocr_types.h"

namespace grparse {

// Removes the raster OCR lines that are one CJK character alone on a page
// with Latin text and no line of two or more CJK characters. The
// multilingual recognizer reads a crest, a check box or an icon as the
// nearest ideograph; on a Latin page such a line is a mark, not text, and a
// tall one joins the stacked lines of a logo into one visual line. A glyph
// that is the only text of a check box region stays: the item, and with it
// whether the box is ticked, exists only through that line. Returns how
// many lines it removed.
size_t drop_lone_cjk_marks(std::vector<OcrLine>* lines, const std::vector<LayoutRegion>& regions);

}  // namespace grparse
