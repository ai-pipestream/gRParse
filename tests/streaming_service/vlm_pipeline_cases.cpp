// The VLM pipeline's Document: its identity, its losses and its offsets.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "grparse/service_version.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace streaming_service_test {
namespace {

// Answers every page image with a one-text page Document.
class OneTextVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    std::vector<uint32_t> pages;
    while (stream->Read(&request)) {
      if (request.has_page_image()) pages.push_back(request.page_image().page_no());
    }
    for (const uint32_t page_no : pages) {
      ai::pipestream::vlm::v1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("vlm page");
      text->mutable_base()->mutable_parent()->set_ref("#/body");
      page->mutable_document()->mutable_body()->set_self_ref("#/body");
      page->mutable_document()->mutable_body()->add_children()->set_ref("#/texts/0");
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(static_cast<uint32_t>(pages.size()));
    done.mutable_complete()->set_pages_ok(static_cast<uint32_t>(pages.size()));
    stream->Write(done);
    return grpc::Status::OK;
  }
};

}  // namespace

// The VLM pipeline returns before the collector merge, and its document
// still names the parse that produced it, so its chunks get keys too.
void verify_vlm_pipeline_document_carries_the_parse_identity() {
  OneTextVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  request.mutable_request()->mutable_convert_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  request.mutable_request()->set_include_converted_doc(true);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
  const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline chunking failed: " + status.error_message());
  require(response.response().documents_size() == 1, "the converted document rides along");
  const auto& identity = response.response().documents(0).content().doc().parse();
  require(identity.producer() == std::string(grparse::kServiceVersion) &&
              identity.options_digest() ==
                  grparse::options_digest(request.request().convert_options()) &&
              identity.settings_digest() == grparse::settings_digest() &&
              !identity.build().empty(),
          "the VLM document names the build, settings and options that produced it");
  require(response.response().chunks_size() == 1 &&
              response.response().chunks(0).text() == "vlm page" &&
              response.response().chunks(0).producer() == identity.producer() &&
              response.response().chunks(0).chunk_key().size() == 64,
          "the VLM document's chunk carries its producer and storage key");
}

namespace {

// Answers the page it is sent with a page Document whose table grid the peer
// dropped at a cap, then closes with a trailer that counts one page document
// more than it sent.
class LossyVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse event;
    auto* page = event.mutable_page_document();
    page->set_page_no(1);
    auto* text = page->mutable_document()->add_texts()->mutable_text();
    text->mutable_base()->set_self_ref("#/texts/0");
    text->mutable_base()->set_text("vlm page");
    (*page->mutable_document()->mutable_pages())[1].set_page_no(1);
    auto* warning = page->add_warnings();
    warning->set_code(ai::pipestream::vlm::v1::PAGE_WARNING_CODE_TABLE_GRID_OMITTED);
    warning->set_message("grid above the cell budget");
    stream->Write(event);
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(1);
    done.mutable_complete()->set_pages_ok(2);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

}  // namespace

// What the VLM leg lost reaches the caller typed: the peer's page warning
// and the leg's own trailer check arrive on Document.warnings with their
// code, their page and the collector's name, not as words alone.
void verify_vlm_pipeline_losses_reach_the_caller_typed() {
  LossyVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline conversion failed: " + status.error_message());

  const docv1::CollectorWarning* grid = nullptr;
  const docv1::CollectorWarning* counts = nullptr;
  for (const auto& warning : response.response().document().doc().warnings()) {
    if (warning.code() == docv1::WARNING_CODE_TABLE_GRID_OMITTED) grid = &warning;
    if (warning.code() == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH) counts = &warning;
  }
  require(grid != nullptr && grid->source().collector() == "vlm-convert" &&
              grid->has_page_no() && grid->page_no() == 1 && !grid->message().empty(),
          "the peer's page warning arrives with its code and page");
  require(counts != nullptr && counts->source().collector() == "vlm-convert" &&
              !counts->has_page_no() && !counts->message().empty(),
          "a trailer that miscounts the stream arrives as a typed count mismatch");
}

namespace {

// Converts page 1 and refuses page 2 for its size the way grpc-vlm-convert
// does since its #55: a PageRaw with PAGE_ERROR_CODE_PAGE_TOO_LARGE, and the
// stream goes on to its trailer.
class OversizedPageVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse event;
    auto* page = event.mutable_page_document();
    page->set_page_no(1);
    auto* text = page->mutable_document()->add_texts()->mutable_text();
    text->mutable_base()->set_self_ref("#/texts/0");
    text->mutable_base()->set_text("vlm page");
    (*page->mutable_document()->mutable_pages())[1].set_page_no(1);
    stream->Write(event);
    ai::pipestream::vlm::v1::ConvertPagesResponse refused;
    auto* raw = refused.mutable_page_raw();
    raw->set_page_no(2);
    raw->set_error_code(ai::pipestream::vlm::v1::PAGE_ERROR_CODE_PAGE_TOO_LARGE);
    raw->set_error("page PNG of 40000000 bytes is above the 33554432 byte cap");
    stream->Write(refused);
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(2);
    done.mutable_complete()->set_pages_ok(1);
    done.mutable_complete()->set_pages_failed(1);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

}  // namespace

// A page grpc-vlm-convert refuses for its size does not fail the parse: the
// request answers OK with the page that converted, and the refused page is
// on Document.warnings with its page, the collector's name and the code that
// means only this (PAGE_TOO_LARGE), where a failed model call has another.
void verify_vlm_pipeline_oversized_page_fails_alone_typed() {
  OversizedPageVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  // Two pages, so one can convert beside the one that is refused.
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff",
                            std::vector<cv::Mat>{cv::Mat(16, 12, CV_8UC3, cv::Scalar(1, 2, 3)),
                                                 cv::Mat(16, 12, CV_8UC3, cv::Scalar(2, 2, 3))},
                            tiff),
          "encode the two-page fixture");
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("pages.tiff");
  source->set_base64_string(grparse::encode_base64(tiff.data(), tiff.size()));
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "an oversized page must not fail the conversion: " +
                           status.error_message());

  const docv1::Document& document = response.response().document().doc();
  require(document.texts_size() == 1 && document.texts(0).text().base().text() == "vlm page",
          "the page that converted is in the document: " +
              std::to_string(document.texts_size()) + " texts");
  const docv1::CollectorWarning* refused = nullptr;
  for (const auto& warning : document.warnings()) {
    require(warning.code() != docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED,
            "no model was called for the refused page: " + warning.message());
    require(warning.code() != docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE,
            "the refused page has its own code, not the in-process models': " +
                warning.message());
    if (warning.code() == docv1::WARNING_CODE_PAGE_TOO_LARGE) refused = &warning;
  }
  require(refused != nullptr && refused->source().collector() == "vlm-convert" &&
              refused->has_page_no() && refused->page_no() == 2 &&
              refused->message().contains("above the 33554432 byte cap"),
          "the refused page arrives typed, on its page, with the peer's words: " +
              std::to_string(document.warnings_size()) + " warnings");
}

// The offset table is derived from the final Document, so a VLM-pipeline
// conversion has one like every other path: ConvertSource returns its rows,
// and the chunker, which reads the same table, gives each chunk its span.
void verify_vlm_pipeline_response_carries_text_offsets() {
  OneTextVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  auto* options = request.mutable_request()->mutable_options();
  options->set_pipeline(pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline conversion failed: " + status.error_message());
  const auto& converted = response.response();
  require_equal(converted.text_offsets_size(), 1,
                "a VLM-pipeline response carries one offset row per text item");
  const auto& row = converted.text_offsets(0);
  require(row.self_ref() == "#/texts/0" && row.utf_start() == 0 &&
              row.utf_end() == std::string_view("vlm page").size(),
          "the row spans the VLM page's text: " + row.ShortDebugString());
  require_equal(converted.chunks_size(), 1, "the VLM document chunks into its one text");
  const auto& chunk = converted.chunks(0);
  require(chunk.has_start_offset() && chunk.has_end_offset() && chunk.start_offset() == 0 &&
              chunk.end_offset() == static_cast<std::int64_t>(row.utf_end()),
          "the VLM document's chunk carries its span in the offset stream: " +
              chunk.ShortDebugString());
}

}  // namespace streaming_service_test
