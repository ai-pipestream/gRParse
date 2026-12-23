// A resize reads only the image it is given. Each source here ends where a
// page nobody may read begins, so a read past its last row stops the test with
// a segmentation fault. On arm64 the KleidiCV that OpenCV 5.0.0 downloads by
// itself (26.03) does read that far; the image builds take a later one.
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <format>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "support/check.h"

namespace {

using grparse_test::require;

const cv::Scalar kInk(200, 120, 40);

// An image of one colour whose last byte is the last one before an unreadable
// page.
class GuardedImage {
 public:
  GuardedImage(cv::Size size, int type) {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t bytes = static_cast<size_t>(size.area()) * CV_ELEM_SIZE(type);
    const size_t body = (bytes + page - 1) / page * page;
    mapped_ = body + page;
    void* const at =
        mmap(nullptr, mapped_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(at != MAP_FAILED, "memory for a guarded image");
    base_ = static_cast<uint8_t*>(at);
    require(mprotect(base_ + body, page, PROT_NONE) == 0, "the page after the image is unreadable");
    image_ = cv::Mat(size, type, base_ + body - bytes);
    image_.setTo(kInk);
  }
  ~GuardedImage() { munmap(base_, mapped_); }
  GuardedImage(const GuardedImage&) = delete;
  GuardedImage& operator=(const GuardedImage&) = delete;

  const cv::Mat& image() const { return image_; }

 private:
  uint8_t* base_ = nullptr;
  size_t mapped_ = 0;
  cv::Mat image_;
};

void require_resized(const cv::Mat& source, cv::Size to) {
  cv::Mat resized;
  cv::resize(source, resized, to);
  const cv::Mat expected(to, source.type(), kInk);
  require(cv::norm(resized, expected, cv::NORM_INF) <= 1,
          std::format("a one-colour {}x{} image keeps its colour at {}x{}", source.cols, source.rows,
                      to.width, to.height));
}

// The engines round a side to what their model takes, so a page or a crop is
// often made only a few rows smaller.
void verify_slightly_smaller_stays_inside() {
  for (const int type : {CV_8UC1, CV_8UC3}) {
    for (const cv::Size from : {cv::Size(1700, 2200), cv::Size(640, 480), cv::Size(200, 97)}) {
      const GuardedImage source(from, type);
      for (int less = 1; less <= 40; ++less) {
        require_resized(source.image(), cv::Size(from.width - less, from.height - less));
      }
    }
  }
}

// The layout grid, the figure classifier and the table model.
void verify_model_inputs_stay_inside() {
  for (const cv::Size from : {cv::Size(1700, 2200), cv::Size(800, 646), cv::Size(97, 200)}) {
    const GuardedImage source(from, CV_8UC3);
    for (const cv::Size to : {cv::Size(640, 640), cv::Size(224, 224), cv::Size(488, 488)}) {
      require_resized(source.image(), to);
    }
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("resize-bounds-test", "all checks passed", {
      verify_slightly_smaller_stays_inside,
      verify_model_inputs_stay_inside,
  });
}
