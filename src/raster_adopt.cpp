#include "raster_adopt.h"

#include <utility>

namespace grparse {
namespace {

// Frees an adopted raster's string when the last Mat sharing it lets go.
// Only deallocate ever runs for the buffers adopt_raster_pixels makes; a Mat
// that is later re-created at another size allocates through OpenCV's own
// allocator, which the two allocate overrides hand on to.
class StringOwningAllocator final : public cv::MatAllocator {
 public:
  cv::UMatData* allocate(int dims, const int* sizes, int type, void* data, size_t* step,
                         cv::AccessFlag flags, cv::UMatUsageFlags usage) const override {
    return cv::Mat::getStdAllocator()->allocate(dims, sizes, type, data, step, flags, usage);
  }

  bool allocate(cv::UMatData* data, cv::AccessFlag flags, cv::UMatUsageFlags usage) const override {
    return cv::Mat::getStdAllocator()->allocate(data, flags, usage);
  }

  void deallocate(cv::UMatData* data) const override {
    if (data == nullptr) return;
    delete static_cast<std::string*>(data->userdata);
    data->userdata = nullptr;
    delete data;
  }
};

const StringOwningAllocator kStringOwner;

}  // namespace

cv::Mat adopt_raster_pixels(std::string* pixels, int rows, int cols, int type, size_t step) {
  const size_t row_bytes = static_cast<size_t>(cols) * CV_ELEM_SIZE(type);
  if (step != row_bytes) {
    // The padded view, compacted: the one case that still copies.
    cv::Mat compact = cv::Mat(rows, cols, type, pixels->data(), step).clone();
    pixels->clear();
    return compact;
  }
  auto* owned = new std::string(std::move(*pixels));
  pixels->clear();
  cv::Mat image(rows, cols, type, owned->data(), step);
  auto* storage = new cv::UMatData(&kStringOwner);
  storage->data = storage->origdata = reinterpret_cast<uchar*>(owned->data());
  storage->size = owned->size();
  storage->userdata = owned;
  storage->refcount = 1;
  image.u = storage;
  return image;
}

}  // namespace grparse
