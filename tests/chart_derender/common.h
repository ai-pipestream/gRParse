#pragma once

// What the enrichment cases share: documents with pictures, code and formulas,
// the fake enrich service, and one leg against it.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <unistd.h>

#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/chart_derender.h"
#include "support/check.h"

namespace chart_derender_test {

namespace docv1 = ai::pipestream::document::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;

using grparse_test::require;
using grparse_test::require_equal;

inline const std::string kPng = "\x89PNG\r\n\x1a\nfake-chart-pixels";

inline docv1::PictureItem* add_picture(docv1::Document* document, const std::string& verdict,
                                bool with_image) {
  docv1::PictureItem* picture = document->add_pictures();
  picture->set_self_ref("#/pictures/" + std::to_string(document->pictures_size() - 1));
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  document->mutable_body()->add_children()->set_ref(picture->self_ref());
  if (!verdict.empty()) {
    docv1::PictureClassificationData* classification =
        picture->add_annotations()->mutable_classification();
    classification->set_provenance("figure-classifier");
    docv1::PictureClassificationClass* top = classification->add_predicted_classes();
    top->set_class_name(verdict);
    top->set_confidence(0.9);
    docv1::PictureClassificationClass* second = classification->add_predicted_classes();
    second->set_class_name("other");
    second->set_confidence(0.1);
  }
  if (with_image) {
    docv1::ImageRef* image = picture->mutable_image();
    image->set_mimetype("image/png");
    image->set_uri("data:image/png;base64," + grparse::encode_base64(kPng.data(), kPng.size()));
  }
  return picture;
}

// The document the leg sees after a parse: a raster bar chart with pixels,
// a photo, an office chart already bound to its typed table, and a chart
// verdict whose picture carries no pixels.
inline docv1::Document sample_document() {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.set_name("charts.png");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  add_picture(&document, "bar_chart", true);
  add_picture(&document, "other", true);
  docv1::PictureItem* office = add_picture(&document, "", true);
  office->set_label(docv1::DOC_ITEM_LABEL_CHART);
  office->add_annotations()->mutable_tabular_chart()->set_title("Office chart");
  add_picture(&document, "pie_chart", false);
  return document;
}

inline enrichv1::ChartTable canned_table(const std::string& title) {
  enrichv1::ChartTable chart;
  chart.set_title(title);
  chart.set_csv("Region,Q1\nNorth,120\nSouth,80\n");
  docv1::TableData* table = chart.mutable_table();
  const char* texts[3][2] = {{"Region", "Q1"}, {"North", "120"}, {"South", "80"}};
  for (int row = 0; row < 3; row++) {
    for (int column = 0; column < 2; column++) {
      docv1::TableCell* cell = table->add_table_cells();
      cell->set_start_row_offset_idx(row);
      cell->set_end_row_offset_idx(row + 1);
      cell->set_start_col_offset_idx(column);
      cell->set_end_col_offset_idx(column + 1);
      cell->set_row_span(1);
      cell->set_col_span(1);
      cell->set_text(texts[row][column]);
      if (row == 0) cell->set_column_header(true);
      if (row > 0 && column == 1) cell->mutable_value()->set_number(std::atof(texts[row][column]));
    }
  }
  return chart;
}

enum class FakeMode {
  kAnswer,
  kSkip,
  kRefused,
  kItemTimeout,
  kItemTimeoutThenSlow,
  kEmptyTable,
  kSlow,
  kDuplicate,
  kOutputs,
  kSummarySkipped
};

class FakeEnrichService final : public enrichv1::EnrichService::Service {
 public:
  explicit FakeEnrichService(FakeMode mode) : mode_(mode) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    Seen seen;
    bool first = true;
    while (stream->Read(&request)) {
      if (first) {
        seen.options_first = request.has_options();
        first = false;
      }
      if (request.has_options()) {
        seen.options = request.options();
      } else if (request.has_image()) {
        seen.images_before_complete = seen.images_before_complete && !seen.complete_seen;
        seen.image_refs.push_back(request.image().self_ref());
        seen.image_bytes.push_back(request.image().data());
      } else if (request.has_chunk()) {
        seen.chunk_bytes += request.chunk().data();
        if (request.chunk().complete()) seen.complete_seen = true;
      }
    }
    seen.chunk_parsed = seen.document.ParseFromString(seen.chunk_bytes);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_ = seen;
    }
    ++calls_;
    if (mode_ == FakeMode::kSlow) {
      // Past any client deadline this test sets; the client must not wait.
      for (int tick = 0; tick < 150 && !context->IsCancelled(); tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return grpc::Status::OK;
    }
    // The trailer counts what was written, as grpc-enrich's does.
    uint32_t annotations = 0;
    uint32_t skips = 0;
    const auto write = [&](const enrichv1::EnrichDocumentResponse& one) {
      if (one.has_annotation()) ++annotations;
      if (one.has_skipped()) ++skips;
      stream->Write(one);
    };
    enrichv1::EnrichDocumentResponse event;
    event.mutable_started()->set_chart_extractions(seen.document.pictures_size());
    write(event);
    for (const docv1::PictureItem& picture : seen.document.pictures()) {
      event.Clear();
      if (mode_ == FakeMode::kOutputs || mode_ == FakeMode::kSummarySkipped) {
        // One event per chart output, the way grpc-enrich answers a request
        // carrying ChartExtractionOptions.
        enrichv1::ItemAnnotation* table = event.mutable_annotation();
        table->set_self_ref(picture.self_ref());
        table->set_model("chart-vlm");
        *table->mutable_chart_table() = canned_table("Revenue by region");
        write(event);
        event.Clear();
        if (mode_ == FakeMode::kSummarySkipped) {
          event.mutable_skipped()->set_self_ref(picture.self_ref());
          event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
          event.mutable_skipped()->set_chart_output(enrichv1::CHART_OUTPUT_SUMMARY);
          event.mutable_skipped()->set_detail("chart model returned an empty summary");
        } else {
          enrichv1::ItemAnnotation* summary = event.mutable_annotation();
          summary->set_self_ref(picture.self_ref());
          summary->set_model("chart-vlm");
          summary->mutable_chart_summary()->set_text("Revenue is higher in the North.");
        }
        write(event);
        event.Clear();
        enrichv1::ItemAnnotation* code = event.mutable_annotation();
        code->set_self_ref(picture.self_ref());
        code->set_model("chart-vlm");
        code->mutable_chart_code()->set_text("import matplotlib.pyplot as plt");
        code->mutable_chart_code()->set_language(docv1::CODE_LANGUAGE_LABEL_PYTHON);
        write(event);
        continue;
      }
      if (mode_ == FakeMode::kSkip) {
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
        event.mutable_skipped()->set_detail("endpoint answered 503");
      } else if (mode_ == FakeMode::kItemTimeout || mode_ == FakeMode::kItemTimeoutThenSlow) {
        // grpc-enrich gave up on this item's VLM call; its stream ends OK.
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_TIMEOUT);
        event.mutable_skipped()->set_detail("the per-call timeout was 300 s");
      } else if (mode_ == FakeMode::kRefused) {
        // grpc-enrich's endpoint policy refused the request's endpoint.
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_ENDPOINT_REFUSED);
        event.mutable_skipped()->set_detail("endpoint host is not public");
      } else {
        enrichv1::ItemAnnotation* annotation = event.mutable_annotation();
        annotation->set_self_ref(picture.self_ref());
        annotation->set_model("fake-vlm");
        *annotation->mutable_chart_table() =
            mode_ == FakeMode::kEmptyTable ? enrichv1::ChartTable() : canned_table("Revenue by region");
      }
      write(event);
      // A peer that answers the same picture twice (a retry that also
      // delivered the first answer): the second table must not count.
      if (mode_ == FakeMode::kDuplicate) write(event);
      // Still at work on the next item when the client has heard enough.
      if (mode_ == FakeMode::kItemTimeoutThenSlow) {
        for (int tick = 0; tick < 300 && !context->IsCancelled(); tick++) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
    }
    event.Clear();
    event.mutable_complete()->set_succeeded(annotations);
    event.mutable_complete()->set_skipped(skips);
    write(event);
    return grpc::Status::OK;
  }

  struct Seen {
    bool options_first = false;
    bool images_before_complete = true;
    bool complete_seen = false;
    bool chunk_parsed = false;
    enrichv1::EnrichOptions options;
    std::vector<std::string> image_refs;
    std::vector<std::string> image_bytes;
    std::string chunk_bytes;
    docv1::Document document;
  };

  Seen seen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
  }
  int calls() const { return calls_.load(); }

 private:
  const FakeMode mode_;
  mutable std::mutex mutex_;
  Seen seen_;
  std::atomic<int> calls_{0};
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake enrich server failed to start");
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

inline grparse::ChartDerenderOptions options_for(const std::string& target,
                                          std::chrono::milliseconds timeout =
                                              std::chrono::milliseconds(5000)) {
  grparse::ChartDerenderOptions options;
  options.target = target;
  options.timeout = timeout;
  options.item_timeout = std::chrono::milliseconds(4500);
  options.vlm_endpoint = "http://vlm.test:8085";
  return options;
}

inline grparse::ChartExtractionPreset all_outputs_preset() {
  grparse::ChartExtractionPreset preset;
  preset.id = "charts";
  preset.model = "chart-vlm";
  preset.vlm_endpoint = "http://charts.test:9000";
  preset.chart2summary = true;
  preset.chart2code = true;
  preset.use_natural_language_prompts = true;
  return preset;
}

inline std::vector<grparse::Warning> warnings_coded(const grparse::ChartDerenderReport& report,
                                             docv1::WarningCode code) {
  std::vector<grparse::Warning> found;
  for (const grparse::Warning& warning : report.warnings) {
    if (warning.code == code) found.push_back(warning);
  }
  return found;
}

inline std::string all_messages(const grparse::ChartDerenderReport& report) {
  std::string text;
  for (const grparse::Warning& warning : report.warnings) text += "\n  " + warning.message;
  return text.empty() ? " (no warnings)" : text;
}

}  // namespace chart_derender_test

