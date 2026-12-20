#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"
#include "grparse/warning.h"

namespace grparse {

// A PDF's text layer can draw characters that have no Unicode text (a math
// font with no ToUnicode entry). The PDF backend lists them with the place
// each is drawn at (OcrPage::unmapped_characters). The rest of the text
// layer is good, so only these places are read from the pixels; a page where
// they are a large share is read whole, as a page with a broken layer.

struct UnmappedOptions {
  // A page whose unmapped share is above this is recognized whole.
  // GRPARSE_UNMAPPED_PAGE_OCR_SHARE, 0 to 1.
  double page_ocr_share = 0.1;
  // The mean character confidence a read needs to be taken.
  // GRPARSE_UNMAPPED_MIN_CONFIDENCE, 0 to 1.
  float min_confidence = 0.9F;
};

// Read from the environment once. Throws std::runtime_error on a value that
// is not a number in range.
const UnmappedOptions& unmapped_options();

// One crop to recognize for unmapped characters.
struct UnmappedRead {
  cv::Rect roi;
  // The entries of OcrPage::unmapped_characters this crop is for.
  std::vector<size_t> characters;
  // The line of OcrPage::lines that holds them as raw codes; absent for
  // characters that are in no line.
  std::optional<size_t> line;
};

// The crops that cover every unmapped character that has a place: the whole
// word for characters inside one, and one crop for each run of neighbouring
// characters that are in no word. Pure.
std::vector<UnmappedRead> plan_unmapped_reads(const OcrPage& page, int raster_width, int raster_height);

// `text` with its raw codes replaced by what `read` shows in their place, when
// `read` agrees with every other character of `text`; absent when it does not.
// Spaces are ignored in the comparison. Pure.
std::optional<std::string> fill_raw_codes(std::string_view text, const std::vector<char32_t>& raw_codes,
                                          std::string_view read);

// Puts the recognizer's read of one crop on the page: into the line the
// characters belong to, or as a line of its own. Returns whether it was
// taken; a read that is empty, below `min_confidence`, or at odds with the
// word's known letters is not, and the page is left as it was. A word of four
// or more characters that has no known letter takes a weaker read when the
// read is the word's codes all moved by one amount.
bool apply_unmapped_read(OcrPage* page, const UnmappedRead& read, const OcrPage& crop_read,
                         float min_confidence);

// Reads every unmapped character of `page` from its raster, one crop at a
// time through `recognize`, and puts what was read on the page. Returns how
// many characters stayed unread. The pixels are the page's own raster, so a
// page that needs a handful of characters pays for no second render.
size_t read_unmapped_characters(OcrPage* page, const cv::Mat& raster,
                                const std::function<OcrPage(const cv::Mat&)>& recognize,
                                float min_confidence);

// The page's account of the characters that stayed unread: one warning with
// their number and the number read, absent when none did.
std::optional<Warning> unread_characters_warning(size_t unread, size_t total, int page_number);

}  // namespace grparse
