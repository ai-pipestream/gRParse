// Collector services that finish part of their work and not the rest, for the
// tests of what gRParse reports when a time limit runs out. Test only.
#ifndef GRPARSE_TESTS_SUPPORT_SLOW_SERVICES_H
#define GRPARSE_TESTS_SUPPORT_SLOW_SERVICES_H

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/epub/v1/epub_service.grpc.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "calamine/v1/calamine_service.grpc.pb.h"
#include "support/check.h"

namespace grparse_test::slow {

namespace calaminev1 = calamine::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace emailv1 = ai::pipestream::email::v1;
namespace epubv1 = ai::pipestream::epub::v1;
namespace markupv1 = ai::pipestream::markup::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
using namespace std::chrono_literals;

inline std::chrono::system_clock::time_point in(std::chrono::milliseconds wait) {
  return std::chrono::system_clock::now() + wait;
}

class Served final {
 public:
  explicit Served(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    require(server_ != nullptr && port_ != 0, "the fake service started");
  }
  ~Served() { server_->Shutdown(in(2s)); }
  std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel(address(), grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// Holds a call until its client gives up on it.
inline void stall(grpc::ServerContext* context) {
  while (!context->IsCancelled()) std::this_thread::sleep_for(5ms);
}

inline docv1::Document empty_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  return document;
}

// How a service treats the part of the work that does not finish.
enum class Slow {
  kStalls,    // never answers; the caller's limit ends the call
  kGivesUp,   // answers DEADLINE_EXCEEDED at once: the service's own limit
};

inline grpc::Status be_slow(Slow slow, grpc::ServerContext* context) {
  if (slow == Slow::kGivesUp) {
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "worker budget spent");
  }
  stall(context);
  return grpc::Status(grpc::StatusCode::CANCELLED, "the client left");
}

// Folds a page into one paragraph of its bytes, except a page that says
// "slow".
class SlowPageMarkup final : public markupv1::MarkupParseService::Service {
 public:
  explicit SlowPageMarkup(Slow slow) : slow_(slow) {}
  grpc::Status ParseMarkup(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse, markupv1::ParseMarkupRequest>*
          stream) override {
    markupv1::ParseMarkupRequest request;
    std::string bytes;
    while (stream->Read(&request)) {
      if (!request.has_options()) bytes += request.chunk();
    }
    if (bytes.contains("slow")) return be_slow(slow_, context);
    markupv1::ParseMarkupResponse event;
    *event.mutable_document() = empty_document();
    auto* base = event.mutable_document()->add_texts()->mutable_text()->mutable_base();
    base->set_self_ref("#/texts/0");
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text("read: " + bytes);
    event.mutable_document()->mutable_body()->add_children()->set_ref("#/texts/0");
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  Slow slow_;
};

// A message of two HTML bodies, "fast" and "slow".
class TwoBodyEmail final : public emailv1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>* stream)
      override {
    emailv1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    emailv1::ParseEmailResponse event;
    for (const char* body : {"fast", "slow"}) {
      auto* part = event.mutable_body_part();
      part->set_part_id(body);
      part->set_media_type(emailv1::BODY_MEDIA_TYPE_HTML);
      part->set_text(body);
      stream->Write(event);
      event.Clear();
    }
    *event.mutable_document() = empty_document();
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_state(emailv1::ParseStatus::STATE_OK);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// A book of two chapters, "fast" and "slow".
class TwoChapterEpub final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>* stream)
      override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    docv1::Document skeleton = empty_document();
    epubv1::ParseEpubResponse event;
    uint32_t index = 0;
    for (const std::string chapter : {"fast", "slow"}) {
      auto* sent = event.mutable_chapter();
      sent->set_spine_index(index);
      sent->set_href(chapter + ".xhtml");
      sent->set_media_type("application/xhtml+xml");
      sent->set_content(chapter);
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index++));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(chapter + ".xhtml");
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(2);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// A workbook whose second sheet does not finish, over ParseWorkbook or, when
// `handles`, over the handle calls of a server that predates it.
class SlowSheetCalamine final : public calaminev1::CalamineService::Service {
 public:
  SlowSheetCalamine(Slow slow, bool handles) : slow_(slow), handles_(handles) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    if (handles_) return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "handles only");
    calaminev1::ParseWorkbookRequest frame;
    while (stream->Read(&frame)) {
    }
    calaminev1::ParseWorkbookResponse event;
    name_sheets(event.mutable_metadata()->mutable_metadata());
    stream->Write(event);
    event.Clear();
    event.mutable_range()->set_sheet_index(0);
    one_cell(event.mutable_range()->mutable_event());
    stream->Write(event);
    return be_slow(slow_, context);
  }

  grpc::Status OpenWorkbook(grpc::ServerContext*,
                            grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
                            calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb");
    name_sheets(response->mutable_metadata());
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext* context, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    if (sheets_read_++ > 0) return be_slow(slow_, context);
    calaminev1::StreamWorksheetRangeResponse event;
    one_cell(&event);
    writer->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*, const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }

 private:
  static void name_sheets(calaminev1::Metadata* metadata) {
    for (const char* name : {"Alpha", "Beta"}) {
      auto* sheet = metadata->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    }
  }
  static void one_cell(calaminev1::StreamWorksheetRangeResponse* event) {
    auto* row = event->mutable_rows()->add_rows();
    row->set_row_index(0);
    row->add_values()->set_int_value(42);
  }

  Slow slow_;
  bool handles_;
  std::atomic<int> sheets_read_{0};
};

// A PDF backend that does not finish a form-field read.
class SlowFormBackend final : public pdfv1::PdfBackendService::Service {
 public:
  explicit SlowFormBackend(Slow slow) : slow_(slow) {}
  grpc::Status Parse(grpc::ServerContext* context, const pdfv1::ParseRequest*,
                     grpc::ServerWriter<pdfv1::ParseResponse>*) override {
    return be_slow(slow_, context);
  }

 private:
  Slow slow_;
};

}  // namespace grparse_test::slow

#endif
