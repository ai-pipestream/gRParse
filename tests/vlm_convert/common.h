#pragma once

// What the vlm-convert cases share: the fake peer, a server on a free port,
// and one conversion against it.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "support/check.h"

namespace vlm_convert_test {

namespace vlmv1 = ai::pipestream::vlm::v1;

using grparse_test::require;

class FakeVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    Seen seen;
    bool first = true;
    while (stream->Read(&request)) {
      if (first) {
        seen.options_first = request.has_options();
        first = false;
      }
      if (request.has_options()) {
        seen.options = request.options();
      } else if (request.has_page_image()) {
        seen.page_nos.push_back(request.page_image().page_no());
        seen.page_bytes.push_back(request.page_image().png().size());
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_ = seen;
    }
    ++calls_;
    for (uint32_t page_no : seen.page_nos) {
      vlmv1::ConvertPagesResponse event;
      event.mutable_page_started()->set_page_no(page_no);
      stream->Write(event);
      event.Clear();
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/" + std::to_string(page_no - 1));
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      // The peer names the generation with the provider's verbatim stop
      // reason only, the way a producer older than VlmStopReason does.
      auto* generation = text->mutable_base()->add_source()->mutable_generation();
      generation->set_model("granite-docling");
      generation->set_finish_reason(finish_reason());
      if (const int level = heading_level_.load(); level != 0) {
        auto* header = page->mutable_document()->add_texts()->mutable_section_header();
        header->mutable_base()->set_self_ref("#/texts/" + std::to_string(page_no));
        header->mutable_base()->set_text("heading-" + std::to_string(page_no));
        header->set_level(level);
      }
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      auto* warning = page->add_warnings();
      warning->set_code(vlmv1::PAGE_WARNING_CODE_TABLE_TRUNCATED);
      warning->set_message("kept 500 of 90000 rows");
      warning->set_ref("#/tables/0");
      page->add_warnings()->set_code(static_cast<vlmv1::PageWarningCode>(77));
      if (finish_reason() == "repetition") {
        // grpc-vlm-convert counts a repetition stop as a short page.
        auto* cut = page->add_warnings();
        cut->set_code(vlmv1::PAGE_WARNING_CODE_GENERATION_TRUNCATED);
        cut->set_message("the model's answer ended early (finish reason repetition)");
      }
      stream->Write(event);
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(seen.page_nos.size());
    done.mutable_complete()->set_pages_ok(seen.page_nos.size());
    stream->Write(done);
    return grpc::Status::OK;
  }

  struct Seen {
    bool options_first = false;
    vlmv1::ConvertOptions options;
    std::vector<uint32_t> page_nos;
    std::vector<size_t> page_bytes;
  };

  Seen seen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
  }
  int calls() const { return calls_.load(); }
  // Non-zero: every page document also carries one section header at this
  // raw depth, the way a raw-heading-depth peer format answers.
  void set_heading_level(int level) { heading_level_.store(level); }
  // The verbatim finish_reason every page's generation carries ("length"
  // unless set).
  void set_finish_reason(std::string reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    finish_reason_ = std::move(reason);
  }
  std::string finish_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return finish_reason_;
  }

 private:
  mutable std::mutex mutex_;
  std::string finish_reason_ = "length";
  Seen seen_;
  std::atomic<int> calls_{0};
  std::atomic<int> heading_level_{0};
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake vlm-convert server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }
  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel(target(), grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// A multi-page TIFF of `count` small pages.
inline std::shared_ptr<const std::string> pages_tiff(int count) {
  std::vector<cv::Mat> pages;
  for (int index = 0; index < count; ++index) {
    pages.emplace_back(16, 12, CV_8UC3, cv::Scalar(index + 1, 2, 3));
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()),
                                             tiff.size());
}

}  // namespace vlm_convert_test

