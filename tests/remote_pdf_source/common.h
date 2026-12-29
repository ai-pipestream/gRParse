#pragma once

// What the remote PDF source cases share: the page size of the stand-in
// backends, one with a cache, and how a stand-in is served.

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/remote_page_source.h"
#include "support/check.h"
#include "support/unary_parse_stream.h"

namespace remote_pdf_source_test {

using grparse_test::require;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

inline constexpr double kPageWidthPts = 612.0;
inline constexpr double kPageHeightPts = 792.0;
inline constexpr double kDpi = 144.0;  // scale factor 2 keeps the pixel math legible

inline std::shared_ptr<const std::string> small_document() {
  return std::make_shared<const std::string>("%PDF-handshake-fixture");
}

// The cells the digital-coverage gate wants, on the requested page.
inline void write_cells(pdfv1::ParseResponse* page, uint32_t page_index) {
  auto* chunk = page->mutable_page();
  chunk->set_page_index(page_index);
  double y = 700.0;
  for (int i = 0; i < 5; ++i) {
    auto* cell = chunk->add_text_cells();
    cell->set_text("line number " + std::to_string(i) + " of the fixture");
    cell->mutable_bbox()->set_x0(72.0);
    cell->mutable_bbox()->set_y0(y);
    cell->mutable_bbox()->set_x1(300.0);
    cell->mutable_bbox()->set_y1(y + 12.0);
    cell->set_font_size(12.0);
    y -= 150.0;
  }
}

// A backend with the server side of the content-addressed handshake: a
// hash-only request misses with LOAD_STATUS_BYTES_REQUIRED until the bytes
// arrive once, after which the hash alone serves. Every request is counted
// by shape so the test can assert what crossed the wire.
class CachingFakeBackend final : public grparse_test::UnaryParseStreamBackend {
 public:
  struct WireCount {
    int calls = 0;
    int hash_only = 0;
    int with_bytes = 0;
    size_t data_bytes = 0;
  };

  WireCount probe;
  WireCount parse;
  WireCount render;
  std::string hash_on_lookup;
  std::string hash_on_upload;

  void clear_cache() {
    const std::lock_guard<std::mutex> lock(mutex_);
    cached_.clear();
  }

  void reset_counts() {
    const std::lock_guard<std::mutex> lock(mutex_);
    probe = WireCount{};
    parse = WireCount{};
    render = WireCount{};
    hash_on_lookup.clear();
    hash_on_upload.clear();
  }

  grpc::Status Probe(grpc::ServerContext*, const pdfv1::ProbeRequest* request,
                     pdfv1::ProbeResponse* response) override {
    auto* caps = response->mutable_capabilities();
    caps->set_backend_name("caching-fake");
    caps->set_engine_version("test");
    const pdfv1::LoadStatus verdict = admit(request->document(), probe);
    caps->set_load_status(verdict);
    if (verdict == pdfv1::LOAD_STATUS_OK) caps->set_page_count(2);
    return grpc::Status::OK;
  }

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest* request,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    const pdfv1::LoadStatus verdict = admit(request->document(), parse);
    pdfv1::ParseResponse header;
    auto* caps = header.mutable_header()->mutable_capabilities();
    caps->set_backend_name("caching-fake");
    caps->set_load_status(verdict);
    if (verdict != pdfv1::LOAD_STATUS_OK) {
      writer->Write(header);
      return grpc::Status::OK;
    }
    caps->set_page_count(2);
    for (uint32_t i = 0; i < 2; ++i) {
      auto* info = header.mutable_header()->add_pages();
      info->set_page_index(i);
      info->set_width_pts(kPageWidthPts);
      info->set_height_pts(kPageHeightPts);
    }
    writer->Write(header);

    pdfv1::ParseResponse page;
    write_cells(&page, request->pages().begin());
    writer->Write(page);
    return grpc::Status::OK;
  }

  grpc::Status Render(grpc::ServerContext*, const pdfv1::RenderRequest* request,
                      grpc::ServerWriter<pdfv1::RenderResponse>* writer) override {
    const pdfv1::LoadStatus verdict = admit(request->document(), render);
    if (verdict != pdfv1::LOAD_STATUS_OK) {
      // A cache miss on Render arrives as the one-message head stream.
      pdfv1::RenderResponse head;
      head.mutable_head()->set_load_status(verdict);
      writer->Write(head);
      return grpc::Status::OK;
    }
    const int width = static_cast<int>(kPageWidthPts * request->dpi() / 72.0);
    const int height = static_cast<int>(kPageHeightPts * request->dpi() / 72.0);
    pdfv1::RenderResponse msg;
    auto* raster = msg.mutable_raster();
    raster->set_page_index(request->pages().begin());
    raster->set_width_px(width);
    raster->set_height_px(height);
    raster->set_stride_bytes(width * 3);
    raster->set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
    raster->set_dpi(request->dpi());
    raster->set_pixels(std::string(static_cast<size_t>(width) * height * 3, '\0'));
    writer->Write(msg);
    return grpc::Status::OK;
  }

 private:
  // Counts the request and answers the cache verdict: OK when the bytes are
  // attached (and caches them under the hash), BYTES_REQUIRED on a hash-only
  // miss, OK on a hash-only hit.
  pdfv1::LoadStatus admit(const pdfv1::PdfDocument& document, WireCount& count) {
    const std::lock_guard<std::mutex> lock(mutex_);
    count.calls += 1;
    if (!document.data().empty()) {
      count.with_bytes += 1;
      count.data_bytes += document.data().size();
      if (document.has_sha256()) {
        hash_on_upload = document.sha256();
        cached_.insert(document.sha256());
      }
      return pdfv1::LOAD_STATUS_OK;
    }
    count.hash_only += 1;
    hash_on_lookup = document.sha256();
    require(document.has_sha256() && document.sha256().size() == 64,
            "a hash-only request carries a 64-character hex sha256");
    return cached_.contains(document.sha256()) ? pdfv1::LOAD_STATUS_OK
                                               : pdfv1::LOAD_STATUS_BYTES_REQUIRED;
  }

  std::mutex mutex_;
  std::set<std::string> cached_;
};

// Starts a fake backend on its own port; returns the target. The server
// outlives the caller's scope by reference.
template <typename Service>
std::string serve(Service& backend, std::unique_ptr<grpc::Server>& server) {
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&backend);
  server = builder.BuildAndStart();
  require(server != nullptr && port != 0, "fake backend started");
  if constexpr (std::is_base_of_v<grparse_test::UnaryParseStreamBackend, Service>) {
    backend.serve_stream_on(*server);
  }
  return "127.0.0.1:" + std::to_string(port);
}

// Stops a stand-in once the sources on it are closed. A closed source has
// ended its stream, so there is no call left to wait for; the bound is only
// reached when a stream outlives its source.
inline void stop(grpc::Server& server) {
  const auto bound = std::chrono::system_clock::now() + std::chrono::seconds(10);
  server.Shutdown(bound);
  require(std::chrono::system_clock::now() < bound, "no stream outlives its source");
}

// Expects the block to raise InvalidDocument naming the load status.
template <typename Fn>
bool throws_load_status(Fn&& fn, const std::string& status_name) {
  try {
    fn();
  } catch (const grparse::InvalidDocument& error) {
    return std::string(error.what()).find(status_name) != std::string::npos;
  }
  return false;
}

}  // namespace remote_pdf_source_test
