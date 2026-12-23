// The ebcdic collector and its layout.

#include "cases.h"
#include "common.h"

#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace document_collectors_test {

namespace ebcdicv1 = ai::pipestream::ebcdic::v1;

namespace {

class FakeEbcdicService final : public ebcdicv1::EbcdicParseService::Service {
 public:
  grpc::Status ParseEbcdic(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ebcdicv1::ParseEbcdicResponse, ebcdicv1::ParseEbcdicRequest>*
          stream) override {
    ebcdicv1::ParseEbcdicRequest request;
    ebcdicv1::ParseOptions options;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
      } else {
        bytes += request.chunk();
      }
    }
    const bool typed = options.has_layout() && options.layout().records_size() == 1 &&
                       options.layout().records(0).name() == "CUSTOMER";
    const bool legacy = options.layout_json() == R"({"records": []})";
    if (!(typed || legacy) || !options.emit_document() || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake ebcdic expects the layout as the request gave it");
    }
    ebcdicv1::ParseEbcdicResponse event;
    *event.mutable_document() = canned_document("ebcdic");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(ebcdicv1::WARNING_CODE_TRAILING_PARTIAL_RECORD);
    warning->set_message("7 bytes left over");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_ebcdic_forwards_layout_and_collects() {
  FakeEbcdicService service;
  ServerFixture server(&service);
  ebcdicv1::ParseOptions options;
  options.mutable_layout()->add_records()->set_name("CUSTOMER");
  const auto outcome =
      grparse::collect_ebcdic_document(server.channel(), options, "\xC1\xC2\xC3");
  require(outcome.success, "ebcdic collection succeeds: " + outcome.error);
  // The deprecated JSON form still reaches the collector's own layout_json.
  ebcdicv1::ParseOptions legacy;
  legacy.set_layout_json(R"({"records": []})");
  require(grparse::collect_ebcdic_document(server.channel(), legacy, "\xC1").success,
          "the deprecated layout JSON is forwarded verbatim");
  require(outcome.document.texts(0).text().base().text() == "from ebcdic",
          "the ebcdic Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "WARNING_CODE_TRAILING_PARTIAL_RECORD: 7 bytes left over",
          "structured ebcdic warnings flatten with their code");
}

void verify_ebcdic_without_layout_never_dials() {
  // No server behind the channel: the layout check must fire first.
  const auto channel = grpc::CreateChannel("127.0.0.1:1", grpc::InsecureChannelCredentials());
  const auto outcome =
      grparse::collect_ebcdic_document(channel, ebcdicv1::ParseOptions(), "\xC1");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "a missing layout is the caller's error, reported before dialing");
  require(outcome.error.contains("ebcdic_layout"),
          "the error names the option that was missing");
}

}  // namespace document_collectors_test

