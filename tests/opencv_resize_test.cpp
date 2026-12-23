// What the page and picture code relies on from OpenCV's resize, which on arm64
// is KleidiCV's. Two of its releases fail here: 26.03, which OpenCV 5.0.0 takes
// by itself, reads past the last row of an image, and 26.06 halves a picture
// with an odd side by the wrong filter. The image builds take a later one.
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "support/check.h"

namespace {

using grparse_test::require;

const cv::Scalar kInk(200, 120, 40);

// An image of one colour whose last byte is the last one before an unreadable
// page, so a read past its last row stops the test with a segmentation fault.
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
// often made only a few rows smaller. 26.03 reads too far when an image loses
// up to one row in 256: here the page up to 8 rows less, and 640x480 one less.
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

// The layout grid, the figure classifier and the table model. A source as wide
// as its target is only made less high.
void verify_model_inputs_stay_inside() {
  for (const cv::Size from : {cv::Size(1700, 2200), cv::Size(800, 646), cv::Size(97, 200),
                              cv::Size(640, 642)}) {
    const GuardedImage source(from, CV_8UC3);
    for (const cv::Size to : {cv::Size(640, 640), cv::Size(224, 224), cv::Size(488, 488)}) {
      require_resized(source.image(), to);
    }
  }
}

// Page previews and picture crops at half size: each pixel is the mean of the
// four it stands for, whether or not the sides are even.
void verify_half_size_is_the_mean() {
  cv::RNG noise(1);
  for (const cv::Size from : {cv::Size(1700, 2200), cv::Size(1699, 2200), cv::Size(1700, 2199),
                              cv::Size(641, 481)}) {
    cv::Mat source(from, CV_8UC3);
    noise.fill(source, cv::RNG::UNIFORM, 0, 256);
    cv::Mat half;
    cv::resize(source, half, cv::Size(), 0.5, 0.5, cv::INTER_AREA);
    // The last row or column of an odd side has no partner to average with.
    for (int y = 0; y < from.height / 2; ++y) {
      for (int x = 0; x < from.width / 2; ++x) {
        const cv::Vec3i sum = cv::Vec3i(source.at<cv::Vec3b>(2 * y, 2 * x)) +
                              cv::Vec3i(source.at<cv::Vec3b>(2 * y, 2 * x + 1)) +
                              cv::Vec3i(source.at<cv::Vec3b>(2 * y + 1, 2 * x)) +
                              cv::Vec3i(source.at<cv::Vec3b>(2 * y + 1, 2 * x + 1));
        for (int channel = 0; channel < 3; ++channel) {
          const int got = half.at<cv::Vec3b>(y, x)[channel];
          if (std::abs(4 * got - sum[channel]) <= 4) continue;
          require(false, std::format("{}x{} at half size, column {} row {} channel {}: {} and not {}",
                                     from.width, from.height, x, y, channel, got, sum[channel] / 4));
        }
      }
    }
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("opencv-resize-test", "all checks passed", {
      verify_slightly_smaller_stays_inside,
      verify_model_inputs_stay_inside,
      verify_half_size_is_the_mean,
  });
}
