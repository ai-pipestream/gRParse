#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>

#include "remote_pdf_source/cases.h"
#include "remote_pdf_source/common.h"
#include "targets/sha256.h"

namespace remote_pdf_source_test {
namespace {

// A backend that claims the bytes do not match the hash the client computed.
// The client computed that hash itself, so the verdict is a hard error, not
// a retry.
class HashMismatchBackend final : public grparse_test::UnaryParseStreamBackend {
 public:
  int parse_calls = 0;
  int render_calls = 0;

  grpc::Status Probe(grpc::ServerContext*, const pdfv1::ProbeRequest*,
                     pdfv1::ProbeResponse* response) override {
    auto* caps = response->mutable_capabilities();
    caps->set_backend_name("hash-mismatch-fake");
    caps->set_load_status(pdfv1::LOAD_STATUS_OK);
    caps->set_page_count(1);
    return grpc::Status::OK;
  }

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest*,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    parse_calls += 1;
    pdfv1::ParseResponse header;
    auto* caps = header.mutable_header()->mutable_capabilities();
    caps->set_load_status(pdfv1::LOAD_STATUS_HASH_MISMATCH);
    caps->set_load_detail("fixture declares a mismatch");
    writer->Write(header);
    return grpc::Status::OK;
  }

  grpc::Status Render(grpc::ServerContext*, const pdfv1::RenderRequest*,
                      grpc::ServerWriter<pdfv1::RenderResponse>* writer) override {
    render_calls += 1;
    pdfv1::RenderResponse head;
    head.mutable_head()->set_load_status(pdfv1::LOAD_STATUS_HASH_MISMATCH);
    head.mutable_head()->set_load_detail("fixture declares a mismatch");
    writer->Write(head);
    return grpc::Status::OK;
  }
};

// A backend whose cache never fills: BYTES_REQUIRED even after the bytes
// arrive. The client does not retry; it fails hard.
class NeverCachedBackend final : public grparse_test::UnaryParseStreamBackend {
 public:
  int parse_calls = 0;
  bool probe_misses = false;
  int probe_calls = 0;

  grpc::Status Probe(grpc::ServerContext*, const pdfv1::ProbeRequest*,
                     pdfv1::ProbeResponse* response) override {
    probe_calls += 1;
    auto* caps = response->mutable_capabilities();
    caps->set_backend_name("never-cached-fake");
    if (probe_misses) {
      caps->set_load_status(pdfv1::LOAD_STATUS_BYTES_REQUIRED);
      return grpc::Status::OK;
    }
    caps->set_load_status(pdfv1::LOAD_STATUS_OK);
    caps->set_page_count(1);
    return grpc::Status::OK;
  }

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest*,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    parse_calls += 1;
    pdfv1::ParseResponse header;
    header.mutable_header()->mutable_capabilities()->set_load_status(
        pdfv1::LOAD_STATUS_BYTES_REQUIRED);
    writer->Write(header);
    return grpc::Status::OK;
  }
};

}  // namespace

// The open carries the document's sha256 beside the bytes, so the backend
// checks what it assembled and may cache it under the hash; the bytes go
// up once, on the open, and no call is a hash-only lookup.
// GRPARSE_PDF_BACKEND_HANDSHAKE=off leaves the hash out.
void verify_the_open_carries_the_bytes_and_their_hash() {
  const auto doc = small_document();
  CachingFakeBackend caching;
  std::unique_ptr<grpc::Server> caching_server;
  const std::string caching_target = serve(caching, caching_server);

  const auto source = grparse::open_remote_pdf_document(doc, caching_target, kDpi);
  require(source->page_count() == 2, "caching fake reports two pages");
  require(caching.probe.calls == 1 && caching.probe.with_bytes == 1 &&
              caching.probe.hash_only == 0 && caching.probe.data_bytes == doc->size(),
          "the open uploads the document once, with no hash-only lookup first");
  require(caching.hash_on_upload == grparse::targets::sha256_hex(*doc),
          "the open names the sha256 of the bytes it carries");
  require(source->extract_digital_page(1).has_value() &&
              source->extract_digital_page(2).has_value() && !source->render_page(1).empty(),
          "both pages parse and one renders on the open stream");

  setenv("GRPARSE_PDF_BACKEND_HANDSHAKE", "off", 1);
  caching.reset_counts();
  const auto plain = grparse::open_remote_pdf_document(doc, caching_target, kDpi);
  require(plain->page_count() == 2 && caching.probe.with_bytes == 1 &&
              caching.hash_on_upload.empty(),
          "handshake off opens with the bytes and no hash");
  unsetenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
  caching_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

// HASH_MISMATCH is a hard error on every surface: the client computed the
// hash itself, so a mismatch can only be corruption or a bug.
void verify_a_hash_mismatch_is_an_error() {
  const auto doc = small_document();
  HashMismatchBackend mismatch;
  std::unique_ptr<grpc::Server> mismatch_server;
  const std::string mismatch_target = serve(mismatch, mismatch_server);
  const auto source = grparse::open_remote_pdf_document(doc, mismatch_target, kDpi);
  require(throws_load_status([&] { static_cast<void>(source->extract_digital_page(1)); },
                             "HASH_MISMATCH"),
          "a Parse header HASH_MISMATCH raises the typed error");
  require(mismatch.parse_calls == 1, "HASH_MISMATCH is never retried");
  require(throws_load_status([&] { static_cast<void>(source->render_page(1)); },
                             "HASH_MISMATCH"),
          "a Render head HASH_MISMATCH raises the typed error");
  mismatch_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

// A BYTES_REQUIRED for bytes the stream carried is a hard error, on a
// page call and on the open alike; nothing is retried.
void verify_bytes_required_is_an_error() {
  const auto doc = small_document();
  NeverCachedBackend never_cached;
  std::unique_ptr<grpc::Server> never_cached_server;
  const std::string never_cached_target = serve(never_cached, never_cached_server);
  const auto source = grparse::open_remote_pdf_document(doc, never_cached_target, kDpi);
  require(throws_load_status([&] { static_cast<void>(source->extract_digital_page(1)); },
                             "BYTES_REQUIRED"),
          "a BYTES_REQUIRED on a page's parse is a hard error");
  require(never_cached.parse_calls == 1, "the parse is not retried");
  never_cached.probe_misses = true;
  require(throws_load_status(
              [&] { static_cast<void>(grparse::open_remote_pdf_document(doc, never_cached_target, kDpi)); },
              "BYTES_REQUIRED"),
          "a BYTES_REQUIRED on the open fails it");
  require(never_cached.probe_calls == 2, "each open is one call, not retried");
  never_cached_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

}  // namespace remote_pdf_source_test
