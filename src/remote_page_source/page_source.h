#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <google/protobuf/repeated_field.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/pdf_backend_trailer.h"
#include "grparse/pdf_page_frame.h"
#include "grparse/remote_page_source.h"
#include "parse_stream_session.h"

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// A hung backend must not hang the document; consensus mode multiplies
// the exposure, so each RPC carries a deadline sized to its work, or the
// request's own deadline when that comes sooner.
inline constexpr auto kParseDeadline = std::chrono::seconds(300);
inline constexpr auto kRenderDeadline = std::chrono::seconds(600);

// One page's Parse answer (page_source_text.cpp).
struct ParsedPage;

// A PageSource over one PdfBackendService: the calls on its ParseStream are in
// page_source_session.cpp, a page's text layer in page_source_text.cpp and its
// raster in page_source_raster.cpp.
class RemotePdfPageSource final : public PageSource {
 public:
  RemotePdfPageSource(std::shared_ptr<const std::string> bytes, const std::string& target,
                      double render_dpi, std::string precomputed_sha256);

  ~RemotePdfPageSource() override { release_session(); }

  RemotePdfPageSource(const RemotePdfPageSource&) = delete;
  RemotePdfPageSource& operator=(const RemotePdfPageSource&) = delete;

  int page_count() const override;
  uint64_t page_pixels(int page_number) const override;
  std::string backend_name() const override;
  void set_passwords(const DocumentPasswords& passwords) override;
  std::optional<OcrPage> extract_digital_page(int page_number) const override;
  std::vector<Warning> page_warnings(int page_number) const override;
  void set_deadline(std::chrono::system_clock::time_point deadline) override;
  void cancel() override;
  cv::Mat render_page(int page_number) const override;

 private:
  // The document's stream and the calls on it (page_source_session.cpp).
  void open() const;
  void probe() const;
  pdfv1::ProbeResponse open_with(const std::string* password) const;
  void keep_page_pixels(const pdfv1::ParseHeader& header) const;
  pdfv1::ParseHeader start_session(const std::string* password,
                                   std::shared_ptr<ParseStreamSession>* out) const;
  void retire(std::shared_ptr<ParseStreamSession> session) const;
  void release_session() const;
  std::shared_ptr<ParseStreamSession> current_session() const;
  static void check_outcome(const pdfv1::RequestDone& done, const std::string& what);
  StreamAnswer stream_call(pdfv1::ParseStreamRequest request, std::chrono::seconds budget,
                           const std::string& what) const;
  static bool password_status(pdfv1::LoadStatus status);
  void check_page(int page_number) const;

  // A page's text layer (page_source_text.cpp).
  static void add_page_families(google::protobuf::RepeatedField<int>* families);
  static void check_parse_load(const ParsedPage& parsed);
  void keep_warnings(int page_number, const PdfParseTally& tally) const;
  std::optional<cv::Rect> placed_rect(const PdfPageFrame& frame,
                                      const pdfv1::BoundingBox& box) const;
  std::optional<OcrPage> digital_page(ParsedPage parsed, int page_number) const;

  // A page's raster (page_source_raster.cpp).
  void keep_render_warnings(
      int page_number, const google::protobuf::RepeatedPtrField<pdfv1::ParseWarning>& said) const;
  cv::Mat page_raster(pdfv1::PageRaster* raster, int page_number) const;
  static cv::Mat raster_view(const pdfv1::PageRaster& raster);
  cv::Mat at_render_dpi(cv::Mat image, double raster_dpi) const;
  static cv::Mat to_bgr(const cv::Mat& view, pdfv1::PixelFormat format);

  int scaled(double user_space_units) const {
    return static_cast<int>(std::lround(user_space_units * render_scale_));
  }

  std::shared_ptr<const std::string> bytes_;
  const bool handshake_;
  const std::string sha256_;
  const double render_dpi_;
  const double render_scale_;
  const std::string target_;
  std::unique_ptr<pdfv1::PdfBackendService::Stub> stub_;
  // The ParseStream session page calls share; replaced when it ends.
  mutable std::mutex session_mutex_;
  mutable std::shared_ptr<ParseStreamSession> session_;
  // Set once by open(), under open_mutex_.
  mutable std::mutex open_mutex_;
  mutable std::exception_ptr open_failure_;
  mutable int pages_ = 0;
  mutable std::string backend_name_;
  mutable std::unordered_map<int, uint64_t> page_pixels_;
  // The request's candidates (set_passwords(), before the first use) and
  // the one that opened the document, chosen once by open() under
  // open_mutex_; every later call happens after open() returned.
  DocumentPasswords candidates_;
  mutable std::optional<std::string> password_;
  // Guards the request ties: set_deadline() and cancel() arrive from other
  // threads than the page calls.
  mutable std::mutex calls_mutex_;
  std::chrono::system_clock::time_point deadline_ = std::chrono::system_clock::time_point::max();
  bool cancelled_ = false;
  mutable std::set<grpc::ClientContext*> calls_;
  // What each page's latest Parse answer said about itself, by one-based
  // page number; pages are read from several threads.
  mutable std::mutex warnings_mutex_;
  mutable std::map<int, std::vector<Warning>> page_warnings_;
  // What each page's latest Render answer said about its raster, same key
  // and same mutex.
  mutable std::map<int, std::vector<Warning>> render_warnings_;
};

}  // namespace grparse::remote_pdf
