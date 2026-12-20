#include "grparse/ocr_lone_glyph.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/check_box_mark.h"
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

constexpr std::string_view kSelected = "checkbox_selected";
constexpr std::string_view kUnselected = "checkbox_unselected";

std::string_view box_symbol(bool selected) { return selected ? "\u2611" : "\u2610"; }

// The check box region whose only text is the glyph, or null.
const LayoutRegion* check_box_of(size_t glyph, const std::vector<OcrLine>& lines,
                                 const std::vector<LayoutRegion>& regions) {
  for (const LayoutRegion& region : regions) {
    if (region.label != kSelected && region.label != kUnselected) continue;
    if (!inside(region, lines[glyph])) continue;
    bool alone = true;
    for (size_t i = 0; i < lines.size() && alone; ++i) {
      alone = i == glyph || lines[i].text.empty() || !inside(region, lines[i]);
    }
    if (alone) return &region;
  }
  return nullptr;
}

bool in_check_box_region(const OcrLine& line, const std::vector<LayoutRegion>& regions) {
  return std::ranges::any_of(regions, [&](const LayoutRegion& region) {
    return region.label.starts_with("checkbox_") && inside(region, line);
  });
}

// A Latin page: Latin letters, and no line with two or more CJK characters.
// CJK text comes in runs, so one such line means the page is (partly) CJK.
bool latin_page(const std::vector<OcrLine>& lines) {
  bool latin = false;
  for (const OcrLine& line : lines) {
    int cjk = 0;
    for (const char32_t point : code_points(line.text)) {
      if (is_cjk(point)) ++cjk;
      else if (is_latin_letter(point)) latin = true;
    }
    if (cjk >= 2) return false;
  }
  return latin;
}

// Rewrites the line as a check box when it is one. A region that holds a
// label too carries the state already, and the glyph would only be noise.
bool settle_check_box(const cv::Mat& page, size_t glyph, std::vector<OcrLine>* lines,
                      std::vector<LayoutRegion>* regions) {
  OcrLine& line = (*lines)[glyph];
  if (const LayoutRegion* region = check_box_of(glyph, *lines, *regions)) {
    line.text = box_symbol(region->label == kSelected);
    return true;
  }
  if (in_check_box_region(line, *regions)) return false;
  const auto box = find_check_box(page, bounding_box(line));
  if (!box) return false;
  const bool covered = std::ranges::any_of(
      *regions, [&](const LayoutRegion& region) { return inside(region, line); });
  if (!covered) {
    LayoutRegion region;
    region.label = box->selected ? kSelected : kUnselected;
    region.confidence = line.confidence.value_or(0.0F);
    region.left = box->frame.left;
    region.top = box->frame.top;
    region.right = box->frame.right;
    region.bottom = box->frame.bottom;
    regions->push_back(std::move(region));
  }
  line.text = box_symbol(box->selected);
  return true;
}

}  // namespace

LoneMarkCounts settle_lone_cjk_marks(const cv::Mat& page, std::vector<OcrLine>* lines,
                                     std::vector<LayoutRegion>* regions) {
  LoneMarkCounts counts;
  if (!latin_page(*lines)) return counts;
  std::vector<bool> drop(lines->size());
  for (size_t i = 0; i < lines->size(); ++i) {
    const OcrLine& line = (*lines)[i];
    if (line.origin.value_or(TextOrigin::kOcr) != TextOrigin::kOcr || !lone_cjk(code_points(line.text))) continue;
    if (settle_check_box(page, i, lines, regions)) ++counts.check_boxes;
    else drop[i] = true;
  }
  std::vector<OcrLine> kept;
  kept.reserve(lines->size());
  for (size_t i = 0; i < lines->size(); ++i) {
    if (!drop[i]) kept.push_back(std::move((*lines)[i]));
  }
  counts.removed = lines->size() - kept.size();
  *lines = std::move(kept);
  return counts;
}

}  // namespace grparse
