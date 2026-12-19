#include "grparse/ocr_lone_glyph.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/text_geometry.h"

namespace grparse {

namespace {

// Decodes UTF-8 into code points; a malformed byte stands for itself so the
// count stays honest rather than throwing on recognizer output.
std::u32string code_points(std::string_view text) {
  std::u32string out;
  for (size_t i = 0; i < text.size();) {
    const auto lead = static_cast<unsigned char>(text[i]);
    int extra = 0;
    char32_t point = lead;
    if (lead >= 0xF0 && lead < 0xF8) { extra = 3; point = lead & 0x07; }
    else if (lead >= 0xE0) { extra = 2; point = lead & 0x0F; }
    else if (lead >= 0xC0) { extra = 1; point = lead & 0x1F; }
    if (lead >= 0x80 && (extra == 0 || i + extra >= text.size())) {
      out.push_back(lead);
      ++i;
      continue;
    }
    for (int k = 1; k <= extra; ++k) point = (point << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
    out.push_back(point);
    i += 1 + extra;
  }
  return out;
}

bool is_cjk(char32_t point) {
  return (point >= 0x3040 && point <= 0x30FF) ||   // kana
         (point >= 0x3400 && point <= 0x4DBF) ||   // CJK extension A
         (point >= 0x4E00 && point <= 0x9FFF) ||   // CJK unified ideographs
         (point >= 0xAC00 && point <= 0xD7AF) ||   // Hangul syllables
         (point >= 0xF900 && point <= 0xFAFF) ||   // compatibility ideographs
         (point >= 0x20000 && point <= 0x2FA1F);   // supplementary ideographs
}

bool is_latin_letter(char32_t point) {
  return (point >= 'A' && point <= 'Z') || (point >= 'a' && point <= 'z') ||
         (point >= 0xC0 && point <= 0x24F && point != 0xD7 && point != 0xF7);
}

bool blank(char32_t point) { return point == ' ' || point == '\t' || point == 0x3000; }

// The one CJK character of a line that holds nothing else but blanks.
bool lone_cjk(const std::u32string& points) {
  int cjk = 0;
  for (const char32_t point : points) {
    if (blank(point)) continue;
    if (!is_cjk(point)) return false;
    ++cjk;
  }
  return cjk == 1;
}

bool inside(const LayoutRegion& region, const OcrLine& line) {
  return AxisAlignedBox{region.left, region.top, region.right, region.bottom}.contains(bounding_box(line).center());
}

bool only_text_of_a_check_box(size_t glyph, const std::vector<OcrLine>& lines,
                              const std::vector<LayoutRegion>& regions) {
  return std::ranges::any_of(regions, [&](const LayoutRegion& region) {
    if (!region.label.starts_with("checkbox_") || !inside(region, lines[glyph])) return false;
    for (size_t i = 0; i < lines.size(); ++i) {
      if (i != glyph && !lines[i].text.empty() && inside(region, lines[i])) return false;
    }
    return true;
  });
}

}  // namespace

size_t drop_lone_cjk_marks(std::vector<OcrLine>* lines, const std::vector<LayoutRegion>& regions) {
  // CJK text comes in runs: one line with two or more CJK characters means
  // the page is (partly) CJK and every line stays.
  bool latin = false;
  for (const OcrLine& line : *lines) {
    int cjk = 0;
    for (const char32_t point : code_points(line.text)) {
      if (is_cjk(point)) ++cjk;
      else if (is_latin_letter(point)) latin = true;
    }
    if (cjk >= 2) return 0;
  }
  if (!latin) return 0;
  std::vector<OcrLine> kept;
  kept.reserve(lines->size());
  std::vector<bool> drop(lines->size());
  for (size_t i = 0; i < lines->size(); ++i) {
    const OcrLine& line = (*lines)[i];
    drop[i] = line.origin.value_or(TextOrigin::kOcr) == TextOrigin::kOcr &&
              lone_cjk(code_points(line.text)) && !only_text_of_a_check_box(i, *lines, regions);
  }
  for (size_t i = 0; i < lines->size(); ++i) {
    if (!drop[i]) kept.push_back(std::move((*lines)[i]));
  }
  const size_t removed = lines->size() - kept.size();
  *lines = std::move(kept);
  return removed;
}

}  // namespace grparse
