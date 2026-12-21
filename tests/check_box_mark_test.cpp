#include <opencv2/imgproc.hpp>

#include "grparse/check_box_mark.h"
#include "support/check.h"

namespace {

using grparse_test::require;

const cv::Scalar kInk(20, 20, 20);

cv::Mat paper() { return cv::Mat(120, 120, CV_8UC3, cv::Scalar(255, 255, 255)); }

void tick(cv::Mat& page) {
  cv::line(page, {46, 60}, {55, 70}, kInk, 3);
  cv::line(page, {55, 70}, {82, 36}, kInk, 3);
}

void verify_an_empty_box_is_unselected() {
  cv::Mat page = paper();
  cv::rectangle(page, {40, 40, 34, 34}, kInk, 2);
  page.at<cv::Vec3b>(55, 55) = {0, 0, 0};  // scan speckle
  const auto box = grparse::find_check_box(page, {38, 38, 76, 76});
  require(box && !box->selected, "a frame with speckle inside is an empty box");
  require(box->frame.width() >= 33 && box->frame.width() <= 37, "the frame is the printed one");
}

void verify_a_tick_that_leaves_the_frame_is_selected() {
  cv::Mat page = paper();
  cv::rectangle(page, {40, 40, 34, 34}, kInk, 2);
  tick(page);
  const auto box = grparse::find_check_box(page, {38, 34, 84, 76});
  require(box && box->selected, "a tick across the frame is a selected box");
}

void verify_a_box_between_table_rules_is_found() {
  cv::Mat page = paper();
  cv::rectangle(page, {46, 46, 28, 28}, kInk, 2);
  cv::line(page, {36, 0}, {36, 119}, kInk, 2);
  cv::line(page, {86, 0}, {86, 119}, kInk, 2);
  const auto box = grparse::find_check_box(page, {44, 44, 76, 76});
  require(box && !box->selected && box->frame.width() < 32, "the cell's rules are not the box");
}

void verify_other_marks_are_not_boxes() {
  cv::Mat red = paper();
  cv::rectangle(red, {40, 40, 34, 34}, cv::Scalar(40, 30, 200), 3);
  require(!grparse::find_check_box(red, {38, 38, 76, 76}), "a coloured square is a symbol");

  cv::Mat circle = paper();
  cv::circle(circle, {58, 58}, 18, kInk, 2);
  require(!grparse::find_check_box(circle, {38, 38, 78, 78}), "a circle has no straight sides");

  cv::Mat open = paper();
  cv::line(open, {40, 40}, {74, 40}, kInk, 2);
  cv::line(open, {40, 40}, {40, 74}, kInk, 2);
  cv::line(open, {74, 40}, {74, 74}, kInk, 2);
  require(!grparse::find_check_box(open, {38, 38, 76, 76}), "three sides are not a frame");

  cv::Mat filled = paper();
  cv::rectangle(filled, {40, 40, 34, 34}, kInk, cv::FILLED);
  require(!grparse::find_check_box(filled, {38, 38, 76, 76}), "a solid block is not a frame");

  require(!grparse::find_check_box(paper(), {38, 38, 76, 76}), "blank paper has no box");
  require(!grparse::find_check_box(cv::Mat(), {38, 38, 76, 76}), "no raster, no box");
  require(!grparse::find_check_box(paper(), {110, 110, 400, 400}), "a glyph past the edge is clipped");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("check-box-mark-test", {
      verify_an_empty_box_is_unselected,
      verify_a_tick_that_leaves_the_frame_is_selected,
      verify_a_box_between_table_rules_is_found,
      verify_other_marks_are_not_boxes,
  });
}
