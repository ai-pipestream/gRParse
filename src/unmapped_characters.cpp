#include "grparse/unmapped_characters.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <utility>

#include "grparse/text_geometry.h"

namespace grparse {

namespace {

double env_share(const char* name, double fallback) {
  const char* configured = std::getenv(name);
  if (configured == nullptr || *configured == '\0') return fallback;
  char* end = nullptr;
  const double parsed = std::strtod(configured, &end);
  if (*end != '\0' || !(parsed >= 0.0) || !(parsed <= 1.0)) {
    throw std::invalid_argument(std::string(name) + " must be a number between 0 and 1");
  }
  return parsed;
}

// Code points of valid UTF-8; a byte that is not valid stands for itself.
std::u32string decode(std::string_view text) {
  std::u32string out;
  for (size_t i = 0; i < text.size();) {
    const auto lead = static_cast<unsigned char>(text[i]);
    const int extra = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
    if (extra == 0 || i + static_cast<size_t>(extra) >= text.size()) {
      out.push_back(lead);
      ++i;
      continue;
    }
    char32_t point = lead & (0x3F >> extra);
    for (int k = 1; k <= extra; ++k) {
      point = (point << 6) | (static_cast<unsigned char>(text[i + static_cast<size_t>(k)]) & 0x3F);
    }
    out.push_back(point);
    i += 1 + static_cast<size_t>(extra);
  }
  return out;
}

void encode(char32_t point, std::string* out) {
  const auto put = [out](char32_t byte) { out->push_back(static_cast<char>(byte)); };
  if (point < 0x80) {
    put(point);
  } else if (point < 0x800) {
    put(0xC0 | (point >> 6));
    put(0x80 | (point & 0x3F));
  } else if (point < 0x10000) {
    put(0xE0 | (point >> 12));
    put(0x80 | ((point >> 6) & 0x3F));
    put(0x80 | (point & 0x3F));
  } else {
    put(0xF0 | (point >> 18));
    put(0x80 | ((point >> 12) & 0x3F));
    put(0x80 | ((point >> 6) & 0x3F));
    put(0x80 | (point & 0x3F));
  }
}

bool space(char32_t point) { return point == ' ' || point == '\t' || point == 0xA0 || point == 0x3000; }

cv::Rect grown(const cv::Rect& box, int margin, int width, int height) {
  return cv::Rect(box.x - margin, box.y - margin, box.width + 2 * margin, box.height + 2 * margin) &
         cv::Rect(0, 0, width, height);
}

// Next to each other on one printed line: the boxes share most of their
// height and at most half a character's height lies between them.
bool neighbours(const cv::Rect& run, const cv::Rect& next) {
  const int shared = std::min(run.br().y, next.br().y) - std::max(run.y, next.y);
  const int height = std::max(run.height, next.height);
  const int gap = std::max(run.x, next.x) - std::min(run.br().x, next.br().x);
  return 2 * shared > height && 2 * gap <= height;
}

// A crop of one colour: the character drew no ink (a space the font has no
// text for), so there is nothing to read.
bool blank(const cv::Mat& crop) {
  for (int y = 0; y < crop.rows; ++y) {
    const uchar* row = crop.ptr<uchar>(y);
    const uchar* first = crop.ptr<uchar>(0);
    for (size_t x = 0; x < static_cast<size_t>(crop.cols) * crop.elemSize(); ++x) {
      if (std::abs(row[x] - first[x % crop.elemSize()]) > 8) return false;
    }
  }
  return true;
}

// The recognizer's lines of one crop as one string, left to right, with
// their mean confidence.
std::pair<std::string, float> joined(const OcrPage& read) {
  std::vector<const OcrLine*> lines;
  for (const OcrLine& line : read.lines) {
    if (!line.text.empty() && !line.polygon.empty()) lines.push_back(&line);
  }
  std::ranges::stable_sort(lines, {}, [](const OcrLine* line) { return bounding_box(*line).left; });
  std::string text;
  float confidence = 0.0F;
  for (const OcrLine* line : lines) {
    if (!text.empty()) text += ' ';
    text += line->text;
    confidence += line->confidence.value_or(0.0F);
  }
  return {text, lines.empty() ? 0.0F : confidence / static_cast<float>(lines.size())};
}

// Matches text[t..] against read[r..]; every raw code takes the shortest run
// of one to three characters that lets the rest agree.
bool match(const std::u32string& text, const std::vector<bool>& raw, const std::u32string& read, size_t t,
           size_t r, std::vector<std::u32string>* fills) {
  if (t == text.size()) return r == read.size();
  if (!raw[t]) return r < read.size() && read[r] == text[t] && match(text, raw, read, t + 1, r + 1, fills);
  for (size_t take = 1; take <= 3 && r + take <= read.size(); ++take) {
    (*fills)[t] = read.substr(r, take);
    if (match(text, raw, read, t + 1, r + take, fills)) return true;
  }
  return false;
}

// Whether `read` is `word` with every code moved by one amount, as a font
// that numbers its glyphs in alphabet order draws it ("Defendant" is
// "'HIHQGDQW" plus 29). Three letters in four have to agree, so a misread
// letter does not hide it. Raw codes can also be the right letters already,
// so without this a weak read has nothing to speak for it.
bool shifted(std::string_view word, std::string_view read) {
  const std::u32string codes = decode(word);
  std::u32string shown = decode(read);
  std::erase_if(shown, space);
  if (codes.size() < 4) return false;
  std::map<int64_t, size_t> moves;
  for (size_t i = 0; i < std::min(codes.size(), shown.size()); ++i) {
    ++moves[static_cast<int64_t>(shown[i]) - static_cast<int64_t>(codes[i])];
  }
  return std::ranges::any_of(moves, [&codes](const auto& move) {
    return move.first != 0 && 4 * move.second >= 3 * codes.size();
  });
}

}  // namespace

const UnmappedOptions& unmapped_options() {
  static const UnmappedOptions options = [] {
    UnmappedOptions read;
    read.page_ocr_share = env_share("GRPARSE_UNMAPPED_PAGE_OCR_SHARE", read.page_ocr_share);
    read.min_confidence =
        static_cast<float>(env_share("GRPARSE_UNMAPPED_MIN_CONFIDENCE", read.min_confidence));
    return read;
  }();
  return options;
}

std::vector<UnmappedRead> plan_unmapped_reads(const OcrPage& page, int raster_width, int raster_height) {
  std::vector<UnmappedRead> reads;
  std::optional<size_t> open;  // the read whose run of loose characters may go on
  for (size_t i = 0; i < page.unmapped_characters.size(); ++i) {
    const UnmappedCharacter& character = page.unmapped_characters[i];
    if (character.line.has_value()) {
      open.reset();
      const auto same = std::ranges::find(reads, character.line, &UnmappedRead::line);
      if (same != reads.end()) {
        same->characters.push_back(i);
        continue;
      }
      const AxisAlignedBox box = bounding_box(page.lines[*character.line]);
      reads.push_back({cv::Rect(cv::Point(box.left, box.top), cv::Point(box.right, box.bottom)), {i},
                       character.line});
      continue;
    }
    if (!character.box.has_value()) {
      open.reset();
      continue;
    }
    if (open.has_value() && neighbours(reads[*open].roi, *character.box)) {
      reads[*open].roi |= *character.box;
      reads[*open].characters.push_back(i);
      continue;
    }
    open = reads.size();
    reads.push_back({*character.box, {i}, std::nullopt});
  }
  // A margin of a tenth of the height: ink can reach past a font's own box,
  // and more would take in the neighbouring text.
  for (UnmappedRead& read : reads) {
    read.roi = grown(read.roi, std::max(1, read.roi.height / 10), raster_width, raster_height);
  }
  std::erase_if(reads, [](const UnmappedRead& read) { return read.roi.area() <= 0; });
  return reads;
}

std::optional<std::string> fill_raw_codes(std::string_view text, const std::vector<char32_t>& raw_codes,
                                          std::string_view read) {
  const std::u32string points = decode(text);
  std::u32string shown = decode(read);
  std::erase_if(shown, space);
  // A word is a few dozen characters; a longer one is no word to compare.
  if (shown.empty() || points.size() > 64 || shown.size() > 192) return std::nullopt;
  std::vector<bool> raw(points.size());
  size_t found = 0;
  for (size_t i = 0; i < points.size(); ++i) {
    raw[i] = std::ranges::find(raw_codes, points[i]) != raw_codes.end();
    found += raw[i] ? 1 : 0;
  }
  if (found == 0) return std::nullopt;
  // Nothing known to check a read against: it stands as it is.
  if (found == points.size()) return std::string(read);
  std::vector<std::u32string> fills(points.size());
  if (!match(points, raw, shown, 0, 0, &fills)) return std::nullopt;
  std::string out;
  for (size_t i = 0; i < points.size(); ++i) {
    if (!raw[i]) encode(points[i], &out);
    for (const char32_t point : fills[i]) encode(point, &out);
  }
  return out;
}

bool apply_unmapped_read(OcrPage* page, const UnmappedRead& read, const OcrPage& crop_read,
                         float min_confidence) {
  const auto [text, confidence] = joined(crop_read);
  // A word of raw codes alone (struck through, court/4669632 page 40) takes
  // a weak read when the codes themselves bear it out.
  const bool borne_out = read.line.has_value() &&
                         read.characters.size() >= decode(page->lines[*read.line].text).size() &&
                         shifted(page->lines[*read.line].text, text);
  if (text.empty() || (confidence < min_confidence && !borne_out)) return false;
  if (read.line.has_value()) {
    std::vector<char32_t> codes;
    for (const size_t i : read.characters) codes.push_back(page->unmapped_characters[i].raw_code);
    OcrLine& line = page->lines[*read.line];
    std::optional<std::string> filled = fill_raw_codes(line.text, codes, text);
    if (!filled.has_value()) return false;
    line.text = std::move(*filled);
    return true;
  }
  const cv::Rect& roi = read.roi;
  page->lines.push_back(OcrLine{text,
                                {roi.tl(), {roi.br().x, roi.y}, roi.br(), {roi.x, roi.br().y}},
                                confidence,
                                TextOrigin::kOcr});
  return true;
}

size_t read_unmapped_characters(OcrPage* page, const cv::Mat& raster,
                                const std::function<OcrPage(const cv::Mat&)>& recognize,
                                float min_confidence) {
  size_t unread = page->unmapped_characters.size();
  const std::vector<UnmappedRead> reads = plan_unmapped_reads(*page, raster.cols, raster.rows);
  // What the picture reads already put on the page is not read twice.
  std::vector<cv::Rect> recognized;
  for (const OcrLine& line : page->lines) {
    if (line.origin != TextOrigin::kOcr || line.text.empty() || line.polygon.empty()) continue;
    const AxisAlignedBox box = bounding_box(line);
    recognized.emplace_back(cv::Point(box.left, box.top), cv::Point(box.right, box.bottom));
  }
  for (const UnmappedRead& read : reads) {
    if (!read.line.has_value() && blank(raster(read.roi))) {
      unread -= read.characters.size();
      continue;
    }
    const bool covered = !read.line.has_value() && std::ranges::any_of(recognized, [&read](const cv::Rect& box) {
      return 2 * (box & read.roi).area() > read.roi.area();
    });
    if (covered) {
      unread -= read.characters.size();
      continue;
    }
    if (apply_unmapped_read(page, read, recognize(raster(read.roi)), min_confidence)) {
      unread -= read.characters.size();
    }
  }
  return unread;
}

std::optional<Warning> unread_characters_warning(size_t unread, size_t total, int page_number) {
  if (unread == 0) return std::nullopt;
  Warning warning;
  warning.message = "page " + std::to_string(page_number) + ": " + std::to_string(unread) + " of " +
                    std::to_string(total) +
                    " characters with no Unicode text in the PDF could not be read from the page either";
  warning.code = ai::pipestream::document::v1::WARNING_CODE_BACKEND_CONTENT_SKIPPED;
  warning.page_no = page_number;
  return warning;
}

}  // namespace grparse
