// WebVTT parse parity (#515): docling-core #1031 (76afe17), #1088 (0599deb),
// #1029 (5dabd82), and #1066 (68084d4). Always runs a loopback ConvertSource
// check against an in-process MarkupParseService; when
// GRPARSE_E2E_MARKUP_TARGET names a running grpc-markup process, also drives
// all four WebVTT fixtures end to end through DocumentParserService.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace markupv1 = ai::pipestream::markup::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

struct BoundService {
  std::unique_ptr<grpc::Server> server;
  int port = 0;

  explicit BoundService(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to start test service");
  }

  ~BoundService() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }

  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

void add_cue_item(docv1::Document* document, const std::string& id, double start_s, double end_s,
                  const std::string& voice, const std::string& text) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  base->set_orig(text);
  auto* track = base->add_source()->mutable_track();
  if (!id.empty()) track->set_identifier(id);
  track->set_start_time(start_s);
  track->set_end_time(end_s);
  if (!voice.empty()) track->set_voice(voice);
  document->mutable_body()->add_children()->set_ref(ref);
}

class FakeWebVttMarkupService final : public markupv1::MarkupParseService::Service {
 public:
  markupv1::MarkupFormat seen_format = markupv1::MARKUP_FORMAT_UNSPECIFIED;
  bool seen_emit_document = false;
  std::string seen_bytes;
  // An HTML request is answered with a page of this title and <h1>.
  std::string page_title;
  std::string page_h1;

  grpc::Status ParseMarkup(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse, markupv1::ParseMarkupRequest>* stream)
      override {
    markupv1::ParseMarkupRequest request;
    seen_bytes.clear();
    while (stream->Read(&request)) {
      if (request.has_options()) {
        seen_format = request.options().format();
        seen_emit_document = request.options().emit_document();
      }
      if (!request.chunk().empty()) seen_bytes.append(request.chunk());
    }

    if (seen_format == markupv1::MARKUP_FORMAT_HTML) return write_page(stream);

    docv1::Document doc;
    doc.set_schema_name("docling_document_v2");
    doc.set_name("Loopback Talk");
    doc.mutable_origin()->set_mimetype("text/vtt");
    doc.mutable_source_meta()->set_title("Loopback Talk");
    doc.mutable_body()->set_self_ref("#/body");
    doc.mutable_furniture()->set_self_ref("#/furniture");
    add_cue_item(&doc, "  cue-early  ", 1.0, 2.0, "Ann", "\nhello\n  \nworld\n ");
    add_cue_item(&doc, "cue-late", 3.0, 4.0, "", "\nlater\nafter end");

    markupv1::ParseMarkupResponse doc_event;
    *doc_event.mutable_document() = std::move(doc);
    stream->Write(doc_event);

    markupv1::ParseMarkupResponse status_event;
    auto* warning = status_event.mutable_status()->add_warnings();
    warning->set_code(markupv1::WARNING_CODE_MALFORMED_STRUCTURE);
    warning->set_message("cues were not in start time order and were sorted by start time");
    warning->set_count(1);
    stream->Write(status_event);
    return grpc::Status::OK;
  }

 private:
  grpc::Status write_page(
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse, markupv1::ParseMarkupRequest>* stream)
      const {
    markupv1::ParseMarkupResponse event;
    docv1::Document& doc = *event.mutable_document();
    doc.mutable_origin()->set_mimetype("text/html");
    doc.mutable_source_meta()->set_title(page_title);
    doc.mutable_body()->set_self_ref("#/body");
    const auto add = [&doc](docv1::TextItemBase* base, docv1::DocItemLabel label,
                            const std::string& text) {
      base->set_self_ref("#/texts/" + std::to_string(doc.texts_size() - 1));
      base->mutable_parent()->set_ref("#/body");
      base->set_label(label);
      base->set_content_layer(docv1::CONTENT_LAYER_BODY);
      base->set_text(text);
      doc.mutable_body()->add_children()->set_ref(base->self_ref());
    };
    if (!page_h1.empty()) {
      add(doc.add_texts()->mutable_title()->mutable_base(), docv1::DOC_ITEM_LABEL_TITLE, page_h1);
    }
    add(doc.add_texts()->mutable_text()->mutable_base(), docv1::DOC_ITEM_LABEL_TEXT, "prose");
    stream->Write(event);
    markupv1::ParseMarkupResponse trailer;
    trailer.mutable_status();
    stream->Write(trailer);
    return grpc::Status::OK;
  }
};

parsev1::ConvertDocumentResponse convert(parsev1::ParseService::Stub& stub,
                                         const std::string& filename, const std::string& bytes,
                                         parsev1::InputFormat format) {
  parsev1::ConvertSourceRequest req;
  auto* file = req.mutable_request()->add_sources()->mutable_file();
  file->set_filename(filename);
  file->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
  auto* options = req.mutable_request()->mutable_options();
  options->add_from_formats(format);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_TEXT);
  options->add_to_formats(format == parsev1::INPUT_FORMAT_VTT ? parsev1::OUTPUT_FORMAT_VTT
                                                              : parsev1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);

  parsev1::ConvertSourceResponse resp;
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
  const grpc::Status status = stub.ConvertSource(&ctx, req, &resp);
  require(status.ok(), "ConvertSource succeeds: " + status.error_message());
  return resp.response();
}

parsev1::ConvertDocumentResponse convert_vtt(parsev1::ParseService::Stub& stub,
                                             const std::string& filename, const std::string& vtt) {
  return convert(stub, filename, vtt, parsev1::INPUT_FORMAT_VTT);
}

void verify_loopback_vtt_warnings_whitespace_and_export() {
  FakeWebVttMarkupService fake_markup;
  BoundService markup_server(&fake_markup);

  grparse::CollectorTargets targets;
  targets.markup = markup_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  const std::string raw_vtt = "WEBVTT\nKind: captions\n\n00:00:03.000 --> 00:00:04.000\nlater\n";
  const auto response = convert_vtt(*stub, "sample.vtt", raw_vtt);
  require(fake_markup.seen_format == markupv1::MARKUP_FORMAT_VTT &&
              fake_markup.seen_emit_document,
          "INPUT_FORMAT_VTT dials grpc-markup with MARKUP_FORMAT_VTT and emit_document=true");
  require_equal(fake_markup.seen_bytes, raw_vtt, "raw WebVTT bytes reach grpc-markup intact");
  require(response.status() == parsev1::CONVERSION_STATUS_SUCCESS && response.errors_size() == 0,
          "sorted out-of-order cues succeed with a warning instead of failing");

  const docv1::Document& doc = response.document().doc();
  require_equal(doc.texts_size(), 3, "two cues + promoted WEBVTT title land in Document.texts");
  require_equal(doc.body().children(0).ref(), std::string("#/texts/2"),
                "promoted WEBVTT TitleItem leads Document.body");
  require_equal(doc.texts(2).title().base().text(), std::string("Loopback Talk"),
                "WEBVTT source_meta.title promotes to TitleItem");
  require_equal(doc.texts(0).text().base().text(), std::string("\nhello\n  \nworld\n "),
                "repair pass preserves leading, internal, and trailing cue whitespace");
  require_equal(doc.texts(0).text().base().source(0).track().identifier(),
                std::string("  cue-early  "),
                "cue identifier keeps leading and trailing spaces");
  require_equal(doc.texts(1).text().base().text(), std::string("\nlater\nafter end"),
                "span line breaks survive on the second cue");
  require(doc.warnings_size() == 1 && doc.warnings(0).source().collector() == "markup" &&
              doc.warnings(0).message() ==
                  "WARNING_CODE_MALFORMED_STRUCTURE: cues were not in start time order and were "
                  "sorted by start time",
          "out-of-order cue warning is stamped onto Document.warnings");
  require(response.document().exports().vtt().starts_with("WEBVTT Loopback Talk\n") &&
              response.document().exports().vtt().contains("<v Ann>hello\n  \nworld\n </v>") &&
              response.document().exports().vtt().contains("00:00:03.000 --> 00:00:04.000\nlater\nafter end"),
          "OUTPUT_FORMAT_VTT serializes promoted title and cues without dropping payloads");
}

// The title of an HTML page names the document but is not part of what the
// page shows: it leads the body tree in the furniture layer, beside whatever
// heading the page has, and stays out of the page's content.
void verify_loopback_html_title_is_furniture() {
  FakeWebVttMarkupService fake_markup;
  BoundService markup_server(&fake_markup);

  grparse::CollectorTargets targets;
  targets.markup = markup_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  for (const bool page_has_h1 : {false, true}) {
    fake_markup.page_title = "A Page Title";
    fake_markup.page_h1 = page_has_h1 ? "The Heading" : "";
    const auto response =
        convert(*stub, "page.html", "<html></html>", parsev1::INPUT_FORMAT_HTML);
    require(response.status() == parsev1::CONVERSION_STATUS_SUCCESS, "the page converts");
    const docv1::Document& doc = response.document().doc();
    require_equal(doc.texts_size(), page_has_h1 ? 3 : 2, "the title joins the page's own items");
    const auto& title = doc.texts(doc.texts_size() - 1);
    require_equal(title.title().base().text(), std::string("A Page Title"), "the page's title");
    require(title.title().base().content_layer() == docv1::CONTENT_LAYER_FURNITURE,
            "an HTML <title> is furniture");
    require_equal(doc.body().children(0).ref(), title.title().base().self_ref(),
                  "the title leads the body tree");
    require_equal(response.document().exports().md(),
                  std::string(page_has_h1 ? "# The Heading\n\nprose" : "prose"),
                  "the page's content does not show its title");
    for (const parsev1::Chunk& chunk : response.chunks()) {
      require(!chunk.text().contains("A Page Title") &&
                  !std::ranges::contains(chunk.headings(), "A Page Title"),
              "no chunk holds the page's title");
    }
    require(response.chunks_size() > 0, "the page has a chunk");
    // The text stream holds every text item, furniture too, in arena order.
    require_equal(response.document().exports().text(),
                  std::string(page_has_h1 ? "The Heading\nprose\nA Page Title"
                                          : "prose\nA Page Title"),
                  "the text stream ends with the title");
    require_equal(doc.source_meta().title(), std::string("A Page Title"),
                  "the metadata keeps the title");
  }
}

void verify_live_grpc_markup_e2e(const std::string& markup_target) {
  std::println("webvtt-parity-test: running live e2e against grpc-markup at {}", markup_target);
  grparse::CollectorTargets targets;
  targets.markup = markup_target;
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  // 1. #1031: metadata header after WEBVTT skipped; NOTE block only ends on an
  // empty line or a cue timing line; leading/internal/trailing cue whitespace kept.
  {
    const std::string vtt =
        "WEBVTT Weekly Talk\n"
        "Kind: captions\n"
        "Language: en\n"
        "\n"
        "NOTE comment header\n"
        "STYLE inside note\n"
        "\n"
        "  id-1  \n"
        "00:00:01.000 --> 00:00:02.000\n"
        " \n"
        "NOTE inside cue\n"
        "\t\n"
        "kept\n"
        "  \n"
        "\n"
        "00:00:02.500 --> 00:00:03.500\n"
        "after blank\n";
    const auto resp = convert_vtt(*stub, "header-and-blocks.vtt", vtt);
    const auto& doc = resp.document().doc();
    require_equal(doc.texts_size(), 3, "two cues + promoted title (metadata header and NOTE skipped)");
    require_equal(doc.body().children(0).ref(), std::string("#/texts/2"),
                  "promoted WEBVTT title leads Document.body");
    require_equal(doc.texts(2).title().base().text(), std::string("Weekly Talk"),
                  "WEBVTT header description becomes TitleItem");
    require_equal(doc.texts(0).text().base().source(0).track().identifier(),
                  std::string("  id-1  "), "cue identifier whitespace preserved");
    require_equal(doc.texts(0).text().base().text(),
                  std::string(" \nNOTE inside cue\n\t\nkept\n  "),
                  "cue leading, internal, and trailing whitespace lines and NOTE line preserved");
    require_equal(doc.texts(1).text().base().text(), std::string("after blank"),
                  "cue after empty line parsed");
    require(resp.document().exports().vtt().starts_with("WEBVTT Weekly Talk\n"),
            "OUTPUT_FORMAT_VTT round-trips the WEBVTT header description");
  }

  // 2. #1088 and #1029: line breaks preserved right after span start and end tags,
  // including <rt>, plus Forgejo #18 unknown non-cue tags stripped keeping text.
  {
    const std::string vtt =
        "WEBVTT\n\n"
        "00:00:01.000 --> 00:00:02.000\n"
        "<i>\n"
        "alpha</i>\n"
        "beta\n\n"
        "00:00:02.000 --> 00:00:03.000\n"
        "<v Speaker>\n"
        "<ruby>kanji<rt>\n"
        "kana</rt></ruby>\n"
        "<blink.fast>soon</blink> <c.yellow>think</c></v>\n";
    const auto resp = convert_vtt(*stub, "spans.vtt", vtt);
    const auto& doc = resp.document().doc();
    require_equal(doc.texts_size(), 2, "two span cues");
    require_equal(doc.texts(0).text().base().text(), std::string("\nalpha\nbeta"),
                  "line breaks after <i> and </i> preserved");
    require_equal(doc.texts(1).text().base().source(0).track().voice(), std::string("Speaker"),
                  "voice span captured");
    require_equal(doc.texts(1).text().base().text(),
                  std::string("\nkanji\nsoon think"),
                  "line breaks after <v> and </ruby> kept and unknown tag stripped");
    bool saw_ruby_newline = false;
    for (const auto& span : doc.texts(1).text().base().spans()) {
      if (span.has_annotation() && span.annotation() == "\nkana") saw_ruby_newline = true;
    }
    require(saw_ruby_newline, "line break right after <rt> preserved on InlineSpan.annotation");
  }

  // 3. #1066: out-of-order cues accepted, stably sorted by start time, and warned.
  {
    const std::string vtt =
        "WEBVTT\n\n"
        "late\n"
        "00:00:05.000 --> 00:00:06.000\n"
        "third\n\n"
        "tie-a\n"
        "00:00:01.000 --> 00:00:03.000\n"
        "first\n\n"
        "tie-b\n"
        "00:00:01.000 --> 00:00:02.000\n"
        "second\n";
    const auto resp = convert_vtt(*stub, "unsorted.vtt", vtt);
    require(resp.status() == parsev1::CONVERSION_STATUS_SUCCESS, "unsorted VTT succeeds");
    const auto& doc = resp.document().doc();
    require_equal(doc.texts_size(), 3, "all three cues preserved");
    require_equal(doc.texts(0).text().base().text(), std::string("first"), "earliest tie-a first");
    require_equal(doc.texts(1).text().base().text(), std::string("second"), "tie-b keeps order");
    require_equal(doc.texts(2).text().base().text(), std::string("third"), "5s cue sorted last");
    bool saw_sort_warning = false;
    for (const auto& w : doc.warnings()) {
      if (w.source().collector() == "markup" &&
          w.message().contains("cues were not in start time order and were sorted by start time")) {
        saw_sort_warning = true;
      }
    }
    require(saw_sort_warning, "MALFORMED_STRUCTURE warning emitted for out-of-order cues");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("webvtt-parity-test", "all WebVTT parity checks passed", {[] {
    verify_loopback_vtt_warnings_whitespace_and_export();
    verify_loopback_html_title_is_furniture();
    const char* live_target = std::getenv("GRPARSE_E2E_MARKUP_TARGET");
    if (live_target != nullptr && *live_target != '\0') {
      verify_live_grpc_markup_e2e(live_target);
    }
  }});
}
