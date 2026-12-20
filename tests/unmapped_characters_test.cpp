#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/unmapped_characters.h"
#include "support/check.h"

namespace {

using grparse_test::require;

grparse::OcrLine line_at(std::string text, const cv::Rect& box, float confidence = 1.0F) {
  return grparse::OcrLine{std::move(text),
                          {box.tl(), {box.br().x, box.y}, box.br(), {box.x, box.br().y}},
                          confidence};
}

// "ab", two glyphs with no text, "cd", and a word whose last letter is a raw
// code.
grparse::OcrPage formula_page() {
  grparse::OcrPage page{400, 200, {line_at("ab", {10, 20, 30, 20}), line_at("cd", {80, 20, 30, 20}),
                                   line_at("we\xC2\x81", {10, 60, 40, 20})}};
  page.unmapped_characters = {{.box = cv::Rect(44, 20, 12, 20), .raw_code = 2},
                              {.box = cv::Rect(58, 20, 12, 20), .raw_code = 3},
                              {.box = cv::Rect(38, 60, 12, 20), .line = 2, .raw_code = 0x81},
                              {.raw_code = 5}};
  return page;
}

// A white page with a black mark in the middle of every 12 by 20 glyph box
// the cases use.
cv::Mat inked() {
  cv::Mat raster(200, 400, CV_8UC3, cv::Scalar::all(255));
  raster(cv::Rect(46, 24, 4, 12)).setTo(0);
  return raster;
}

void verify_neighbours_share_a_crop_and_a_word_is_read_whole() {
  const auto reads = grparse::plan_unmapped_reads(formula_page(), 400, 200);
  require(reads.size() == 2, "one crop for the two glyphs, one for the word");
  require(reads[0].characters == std::vector<size_t>{0, 1} && !reads[0].line.has_value(),
          "the neighbouring glyphs are one run");
  require(reads[0].roi == cv::Rect(42, 18, 30, 24), "the run's box with its margin");
  require(reads[1].line == 2 && reads[1].roi.contains(cv::Point(11, 61)), "the word is read from its first letter");
}

void verify_far_glyphs_are_read_apart() {
  grparse::OcrPage page{400, 200, {}};
  page.unmapped_characters = {{.box = cv::Rect(10, 20, 12, 20)}, {.box = cv::Rect(60, 20, 12, 20)},
                              {.box = cv::Rect(74, 50, 12, 20)}, {.box = cv::Rect(398, 198, 12, 20)}};
  require(grparse::plan_unmapped_reads(page, 400, 200).size() == 4, "a gap or another line starts a new crop");
}

void verify_a_read_must_agree_with_the_known_letters() {
  const std::vector<char32_t> raw = {0x81};
  require(grparse::fill_raw_codes("we\xC2\x81", raw, "wet") == "wet", "the raw code takes the letter read");
  require(grparse::fill_raw_codes("\xC2\x81nd", raw, "fi nd") == "find", "a ligature takes two letters");
  require(!grparse::fill_raw_codes("we\xC2\x81", raw, "vet").has_value(), "a read that changes a known letter is out");
  require(!grparse::fill_raw_codes("we\xC2\x81", raw, "we").has_value(), "a read with nothing in the place is out");
  require(grparse::fill_raw_codes("\xC2\x81\xC2\x81", raw, "\xCE\xB1") == "\xCE\xB1",
          "with no known letter the read stands as it is");
}

void verify_every_character_is_read_or_counted() {
  grparse::OcrPage page = formula_page();
  std::vector<std::string> answers = {"+=", "wet"};
  size_t calls = 0;
  const cv::Mat raster = inked();
  const size_t unread = grparse::read_unmapped_characters(
      &page, raster,
      [&](const cv::Mat& crop) {
        return grparse::OcrPage{crop.cols, crop.rows, {line_at(answers[calls++], {0, 0, crop.cols, crop.rows}, 0.95F)}};
      },
      0.9F);
  require(unread == 1, "the character with no place is the one left unread");
  require(page.lines.size() == 4 && page.lines[2].text == "wet" && page.lines[3].text == "+=",
          "the word is mended and the run is a line of its own");
  require(page.lines[3].origin == grparse::TextOrigin::kOcr, "which says it was recognized");
  const auto warning = grparse::unread_characters_warning(unread, 4, 7);
  require(warning.has_value() && warning->page_no == 7 && warning->message.contains("1 of 4"),
          "the unread character is reported on its page");
  require(!grparse::unread_characters_warning(0, 4, 7).has_value(), "nothing unread, nothing said");
}

void verify_a_weak_read_changes_nothing() {
  grparse::OcrPage page = formula_page();
  const cv::Mat raster = inked();
  const size_t unread = grparse::read_unmapped_characters(
      &page, raster, [](const cv::Mat&) { return grparse::OcrPage{10, 10, {line_at("we!", {0, 0, 10, 10}, 0.5F)}}; },
      0.9F);
  require(unread == 4 && page.lines.size() == 3 && page.lines[2].text == "we\xC2\x81",
          "a read below the confidence floor leaves the page and counts every character");
}

// court/4669632 page 40: "Defendant" struck through, every character a raw
// code and the read below the floor because of the stroke.
void verify_a_word_of_raw_codes_takes_a_weaker_read() {
  const auto mended = [](const std::string& word, const std::string& read) {
    grparse::OcrPage page{400, 200, {line_at(word, {10, 20, 90, 20})}};
    for (const char code : word) {
      page.unmapped_characters.push_back({.line = 0, .raw_code = static_cast<char32_t>(code)});
    }
    grparse::read_unmapped_characters(
        &page, inked(),
        [&](const cv::Mat&) { return grparse::OcrPage{90, 20, {line_at(read, {0, 0, 90, 20}, 0.5F)}}; }, 0.9F);
    return page.lines[0].text;
  };
  require(mended("'HIHQGDQW", "Defendant") == "Defendant", "every letter is its code plus 29");
  require(mended("'HIHQGDQW", "Defendart") == "Defendart", "one misread letter does not hide that");
  require(mended("'HIHQGDQW", "Def") == "'HIHQGDQW", "a read of far fewer letters is no evidence");
  // ACM "LLM-Specific Utility" page 2: codes that are the right letters, read
  // upside down from a small label.
  require(mended("Llama3.1-8B", "88-'cewen") == "Llama3.1-8B", "right codes are not overwritten");
}

void verify_a_blank_character_is_nothing_to_read() {
  grparse::OcrPage page{400, 200, {}};
  page.unmapped_characters = {{.box = cv::Rect(200, 100, 12, 20), .raw_code = 32}};
  bool called = false;
  const size_t unread = grparse::read_unmapped_characters(
      &page, inked(), [&called](const cv::Mat&) { called = true; return grparse::OcrPage{}; }, 0.9F);
  require(unread == 0 && !called && page.lines.empty(), "a drawn space is no lost character");
}

void verify_a_picture_read_is_not_repeated() {
  grparse::OcrPage page{400, 200, {line_at("x += 1", {30, 15, 80, 30})}};
  page.lines[0].origin = grparse::TextOrigin::kOcr;
  page.unmapped_characters = {{.box = cv::Rect(44, 20, 12, 20), .raw_code = 2}};
  const cv::Mat raster = inked();
  bool called = false;
  const size_t unread = grparse::read_unmapped_characters(
      &page, raster, [&called](const cv::Mat&) { called = true; return grparse::OcrPage{}; }, 0.9F);
  require(unread == 0 && !called && page.lines.size() == 1, "the glyph is already in the picture's text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("unmapped-characters-test", {
      verify_neighbours_share_a_crop_and_a_word_is_read_whole,
      verify_far_glyphs_are_read_apart,
      verify_a_read_must_agree_with_the_known_letters,
      verify_every_character_is_read_or_counted,
      verify_a_weak_read_changes_nothing,
      verify_a_word_of_raw_codes_takes_a_weaker_read,
      verify_a_picture_read_is_not_repeated,
      verify_a_blank_character_is_nothing_to_read,
  });
}
