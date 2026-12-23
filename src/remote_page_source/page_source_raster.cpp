#include "page_source.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <opencv2/imgproc.hpp>

#include "grparse/pdf_backend_trailer.h"
#include "../raster_adopt.h"

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

cv::Mat RemotePdfPageSource::render_page(int page_number) const {
  check_page(page_number);
  pdfv1::ParseStreamRequest request;
  auto* render = request.mutable_render();
  render->set_dpi(render_dpi_);
  render->set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
  render->mutable_pages()->set_begin(static_cast<uint32_t>(page_number - 1));
  render->mutable_pages()->set_end(static_cast<uint32_t>(page_number));
  StreamAnswer answer =
      stream_call(std::move(request), kRenderDeadline, "PDF backend render failed");
  cv::Mat rendered;
  google::protobuf::RepeatedPtrField<pdfv1::ParseWarning> said;
  for (auto& message : answer.messages) {
    if (!message.has_render()) continue;
    auto& frame = *message.mutable_render();
    if (frame.has_head() && frame.head().load_status() != pdfv1::LOAD_STATUS_OK) {
      throw InvalidDocument(
          "PDF backend could not load the document: " +
          pdfv1::LoadStatus_Name(frame.head().load_status()) +
          (frame.head().load_detail().empty() ? "" : " (" + frame.head().load_detail() + ")"));
    }
    if (!frame.has_raster()) continue;
    cv::Mat page = page_raster(frame.mutable_raster(), page_number);
    if (page.empty()) continue;
    rendered = std::move(page);
    // The raster kept is the one whose warnings are kept.
    said = frame.warnings();
  }
  if (rendered.empty()) {
    throw InvalidDocument("PDF page could not be rendered by the backend");
  }
  keep_render_warnings(page_number, said);
  return rendered;
}

// Keeps what the page's Render answer said about its raster (content the
// engine skipped or repaired while drawing) for page_warnings(), beside
// what the page's Parse answer said. A later render of the same page
// replaces what an earlier one left.
void RemotePdfPageSource::keep_render_warnings(
    int page_number, const google::protobuf::RepeatedPtrField<pdfv1::ParseWarning>& said) const {
  std::vector<Warning> warnings =
      render_warnings(backend_name_.empty() ? target_ : backend_name_, page_number, said);
  const std::lock_guard<std::mutex> lock(warnings_mutex_);
  if (warnings.empty()) {
    render_warnings_.erase(page_number);
  } else {
    render_warnings_[page_number] = std::move(warnings);
  }
}

// One raster of the requested page in the fold's BGR at render_dpi; empty
// for a zero-sized one, which the caller skips.
// The page in `raster`, as BGR at the render DPI. A BGR8 raster (what
// gRParse asks for) keeps the bytes that arrived: its pixels move out of
// the response into the image instead of being copied (#528).
cv::Mat RemotePdfPageSource::page_raster(pdfv1::PageRaster* raster, int page_number) const {
  if (raster->width_px() == 0 || raster->height_px() == 0) return {};
  if (raster->page_index() != static_cast<uint32_t>(page_number - 1)) {
    throw InvalidDocument("PDF backend answered with a raster for page " +
                          std::to_string(raster->page_index() + 1) + " instead of page " +
                          std::to_string(page_number));
  }
  const cv::Mat view = raster_view(*raster);  // checks the raster's layout
  cv::Mat bgr = raster->pixel_format() == pdfv1::PIXEL_FORMAT_BGR8
                    ? adopt_raster_pixels(raster->mutable_pixels(), view.rows, view.cols,
                                          view.type(), view.step)
                    : to_bgr(view, raster->pixel_format());
  return at_render_dpi(std::move(bgr), raster->dpi());
}

// The raster is the backend's word on its own layout; a short or
// inconsistent one is a failed page (InvalidDocument, so consensus falls
// over to the next leg), never an out-of-bounds read.
cv::Mat RemotePdfPageSource::raster_view(const pdfv1::PageRaster& raster) {
  int channels = 0;
  switch (raster.pixel_format()) {
    case pdfv1::PIXEL_FORMAT_GRAY8:
      channels = 1;
      break;
    case pdfv1::PIXEL_FORMAT_RGB8:
    case pdfv1::PIXEL_FORMAT_BGR8:
      channels = 3;
      break;
    case pdfv1::PIXEL_FORMAT_RGBA8:
    case pdfv1::PIXEL_FORMAT_BGRA8:
      channels = 4;
      break;
    default:
      throw InvalidDocument("PDF backend answered with an unknown pixel format");
  }
  constexpr uint64_t kMaxDim = static_cast<uint64_t>(std::numeric_limits<int>::max());
  const uint64_t width = raster.width_px();
  const uint64_t height = raster.height_px();
  const uint64_t stride = raster.stride_bytes();
  // The wire fields are 32-bit, so these 64-bit products cannot wrap
  // today; the checked multiply keeps that true if a field ever widens.
  uint64_t row_bytes = 0;
  uint64_t total_bytes = 0;
  const bool wraps = __builtin_mul_overflow(width, static_cast<uint64_t>(channels), &row_bytes) ||
                     __builtin_mul_overflow(height, stride, &total_bytes);
  if (wraps || width > kMaxDim || height > kMaxDim || stride < row_bytes ||
      raster.pixels().size() < total_bytes) {
    throw InvalidDocument("PDF backend answered with a malformed raster (" +
                          std::to_string(width) + "x" + std::to_string(height) + ", stride " +
                          std::to_string(stride) + ", " +
                          std::to_string(raster.pixels().size()) + " bytes)");
  }
  return cv::Mat(static_cast<int>(height), static_cast<int>(width), CV_8UC(channels),
                 const_cast<char*>(raster.pixels().data()), stride);
}

// Digital-text boxes scale by render_dpi/72, so a raster a backend
// rendered at another DPI (one that clamps it, say) is resized to the
// requested one; boxes and pixels then share one frame. A raster without
// a stated DPI is taken as rendered at the requested one.
cv::Mat RemotePdfPageSource::at_render_dpi(cv::Mat image, double raster_dpi) const {
  if (!(raster_dpi > 0.0) || !std::isfinite(raster_dpi)) return image;
  const double factor = render_dpi_ / raster_dpi;
  const double width = std::round(image.cols * factor);
  const double height = std::round(image.rows * factor);
  if (std::abs(width - image.cols) <= 1.0 && std::abs(height - image.rows) <= 1.0) return image;
  // A raster's stated DPI is the backend's word; a tiny one would scale a
  // small raster to an allocation the size of the whole budget, so the
  // resized page is held to the same pixel cap as a decoded image.
  if (width < 1.0 || height < 1.0 || width > std::numeric_limits<int>::max() ||
      height > std::numeric_limits<int>::max() ||
      width * height > static_cast<double>(max_image_pixels())) {
    throw InvalidDocument("PDF backend raster DPI is out of range");
  }
  cv::Mat resized;
  cv::resize(image, resized, cv::Size(static_cast<int>(width), static_cast<int>(height)), 0, 0,
             factor < 1.0 ? cv::INTER_AREA : cv::INTER_LINEAR);
  return resized;
}

// The fold consumes BGR (what the raster path decodes to); backends may
// answer in their native layout.
cv::Mat RemotePdfPageSource::to_bgr(const cv::Mat& view, pdfv1::PixelFormat format) {
  cv::Mat out;
  switch (format) {
    case pdfv1::PIXEL_FORMAT_BGR8:
      return view.clone();
    case pdfv1::PIXEL_FORMAT_RGB8:
      cv::cvtColor(view, out, cv::COLOR_RGB2BGR);
      return out;
    case pdfv1::PIXEL_FORMAT_RGBA8:
      cv::cvtColor(view, out, cv::COLOR_RGBA2BGR);
      return out;
    case pdfv1::PIXEL_FORMAT_BGRA8:
      cv::cvtColor(view, out, cv::COLOR_BGRA2BGR);
      return out;
    case pdfv1::PIXEL_FORMAT_GRAY8:
      cv::cvtColor(view, out, cv::COLOR_GRAY2BGR);
      return out;
    default:
      throw InvalidDocument("PDF backend answered with an unknown pixel format");
  }
}

}  // namespace grparse::remote_pdf
