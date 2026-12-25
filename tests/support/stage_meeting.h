// A recognizer and a detector that finish only when both run at the same time,
// for the test of the page scheduler that wants OCR and layout to overlap.
// Test only.
#ifndef GRPARSE_TESTS_SUPPORT_STAGE_MEETING_H
#define GRPARSE_TESTS_SUPPORT_STAGE_MEETING_H

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "grparse/page_scheduler.h"

namespace grparse_test {

// Two stages meet here: each one waits inside its call until the other has
// started. Stages that run one after the other never meet, however fast the
// machine is, and the first one gives up so the page still finishes.
class StageMeeting {
 public:
  void arrive() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    changed_.notify_all();
    if (!changed_.wait_for(lock, std::chrono::seconds(5), [this] { return arrived_ == 2; })) {
      missed_ = true;
    }
  }
  bool met() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return arrived_ == 2 && !missed_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  int arrived_{0};
  bool missed_{false};
};

class MeetingRecognizer final : public grparse::PageRecognizer {
 public:
  explicit MeetingRecognizer(StageMeeting* meeting) : meeting_(meeting) {}
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    meeting_->arrive();
    return grparse::OcrPage{image.cols, image.rows,
                            {{"ocr", {{0, 0}, {8, 0}, {8, 8}, {0, 8}}}}};
  }

 private:
  StageMeeting* meeting_;
};

class MeetingDetector final : public grparse::RegionDetector {
 public:
  explicit MeetingDetector(StageMeeting* meeting) : meeting_(meeting) {}
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    meeting_->arrive();
    return {grparse::LayoutRegion{"title", 0.9F, 0, 0, 16, 8}};
  }

 private:
  StageMeeting* meeting_;
};

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_STAGE_MEETING_H
