#pragma once

// The markup services that the epub and email cases dial.

#include "common.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"

namespace document_collectors_test {

namespace markupv1 = ai::pipestream::markup::v1;

// Parses the XHTML the book fake hands out: expects the HTML hint, and
// projects a heading per <h1> and a picture per <img src>, so the fold's
// href resolution and placement are exercised end to end. Records every
// dial so the test can prove one leg per XHTML chapter, with the time
// each dial reached it; `delay` (by chapter bytes) holds a dial's answer back
// so the dials can be made to finish out of order.
class HtmlMarkupService final : public markupv1::MarkupParseService::Service {
 public:
  explicit HtmlMarkupService(
      size_t rendezvous_count = 0,
      std::function<std::chrono::milliseconds(const std::string&)> delay = {})
      : rendezvous_count_(rendezvous_count), delay_(std::move(delay)) {}

  grpc::Status ParseMarkup(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse,
                               markupv1::ParseMarkupRequest>* stream) override {
    markupv1::ParseMarkupRequest request;
    markupv1::MarkupFormat format = markupv1::MARKUP_FORMAT_UNSPECIFIED;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        format = request.options().format();
      } else {
        bytes += request.chunk();
      }
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      dials_.push_back(bytes);
      dial_times_.push_back(std::chrono::steady_clock::now());
      dialed_.notify_all();
      ++in_flight_;
      if (in_flight_ > peak_concurrent_) {
        peak_concurrent_ = in_flight_;
      }
      if (rendezvous_count_ > 0) {
        cv_.notify_all();
        cv_.wait_for(lock, std::chrono::seconds(2), [this] {
          return peak_concurrent_ >= rendezvous_count_;
        });
      }
    }
    struct Guard {
      HtmlMarkupService* self;
      ~Guard() {
        std::lock_guard<std::mutex> lock(self->mutex_);
        --self->in_flight_;
      }
    } guard{this};
    if (format != markupv1::MARKUP_FORMAT_HTML) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "book chapters must be dialed with the HTML hint");
    }
    if (delay_) std::this_thread::sleep_for(delay_(bytes));
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    document.mutable_source_meta()->set_title("chapter page title");
    const size_t h1 = bytes.find("<h1>");
    if (h1 != std::string::npos) {
      auto* base = document.add_texts()->mutable_section_header()->mutable_base();
      base->set_self_ref("#/texts/0");
      base->mutable_parent()->set_ref("#/body");
      base->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
      base->set_text(bytes.substr(h1 + 4, bytes.find("</h1>") - h1 - 4));
      base->add_source()->mutable_collector()->set_collector("markup");
      document.mutable_body()->add_children()->set_ref("#/texts/0");
    }
    const size_t src = bytes.find("src=\"");
    if (src != std::string::npos) {
      auto* picture = document.add_pictures();
      picture->set_self_ref("#/pictures/0");
      picture->mutable_parent()->set_ref("#/body");
      picture->mutable_image()->set_mimetype("image/unknown");
      picture->mutable_image()->set_uri(
          bytes.substr(src + 5, bytes.find('"', src + 5) - src - 5));
      picture->add_source()->mutable_collector()->set_collector("markup");
      document.mutable_body()->add_children()->set_ref("#/pictures/0");
    }
    markupv1::ParseMarkupResponse event;
    *event.mutable_document() = document;
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }

  std::vector<std::string> dials() {
    std::lock_guard<std::mutex> lock(mutex_);
    return dials_;
  }

  size_t peak_concurrent() {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_concurrent_;
  }

  // Waits up to `limit` for at least `count` dials to have arrived.
  bool wait_for_dials(size_t count, std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return dialed_.wait_for(lock, limit, [this, count] { return dials_.size() >= count; });
  }

  std::vector<std::chrono::steady_clock::time_point> dial_times() {
    std::lock_guard<std::mutex> lock(mutex_);
    return dial_times_;
  }

 private:
  const size_t rendezvous_count_;
  const std::function<std::chrono::milliseconds(const std::string&)> delay_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable dialed_;
  std::vector<std::chrono::steady_clock::time_point> dial_times_;
  size_t in_flight_ = 0;
  size_t peak_concurrent_ = 0;
  std::vector<std::string> dials_;
};

}  // namespace document_collectors_test

