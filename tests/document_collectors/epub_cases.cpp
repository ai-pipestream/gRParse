// The epub collector: its own Document, and a book folded chapter by chapter
// through the markup collector, whose own case is here too.

#include "cases.h"
#include "markup_fakes.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/epub/v1/epub_service.grpc.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/epub_book.h"
#include "support/check.h"

namespace document_collectors_test {

namespace epubv1 = ai::pipestream::epub::v1;

namespace {

class FakeEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    bool emit_document = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake epub expects emit_document and bytes");
    }
    epubv1::ParseEpubResponse event;
    *event.mutable_document() = canned_document("epub");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(epubv1::PARSE_WARNING_CODE_UNSPECIFIED);
    warning->set_message("odd entry");
    warning->set_href("OEBPS/x.bin");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// Finishes the stream with only a trailer: an epub collector that predates
// emit_document.
class DocumentlessEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    event.mutable_status()->set_chapters_emitted(2);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_epub_collects_document() {
  FakeEpubService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_epub_document(server.channel(), "PK\x03\x04zip");
  require(outcome.success, "epub collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from epub",
          "the epub Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_UNSPECIFIED: odd entry (OEBPS/x.bin)",
          "epub warnings flatten with code and href");
}

void verify_missing_document_event_fails() {
  DocumentlessEpubService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_epub_document(server.channel(), "PK\x03\x04zip");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a trailer without a document event fails the collector");
  require(outcome.error.contains("emit_document"),
          "the failure explains the collector predates emit_document");
}

namespace {

// Streams the epub wire the way the collector does for a two-chapter book:
// the chapters' XHTML and the image bytes as typed events, then the
// skeleton Document (empty chapter groups, a picture by reference), then
// the status trailer.
class BookEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    auto* first = event.mutable_chapter();
    first->set_spine_index(0);
    first->set_href("OPS/ch01.xhtml");
    first->set_media_type("application/xhtml+xml");
    first->set_content("<html><body><h1>One</h1><img src=\"images/a.jpg\"/></body></html>");
    stream->Write(event);
    event.Clear();
    auto* image = event.mutable_resource();
    image->set_href("OPS/images/a.jpg");
    image->set_media_type("image/jpeg");
    image->set_kind(epubv1::RESOURCE_KIND_IMAGE);
    image->set_content("JPEGBYTES");
    stream->Write(event);
    event.Clear();
    auto* second = event.mutable_chapter();
    second->set_spine_index(1);
    second->set_href("OPS/ch02.xhtml");
    second->set_media_type("application/xhtml+xml");
    second->set_content("<html><body><h1>Two</h1></body></html>");
    stream->Write(event);
    event.Clear();
    auto* svg = event.mutable_chapter();
    svg->set_spine_index(2);
    svg->set_href("OPS/plate.svg");
    svg->set_media_type("image/svg+xml");
    svg->set_content("<svg/>");
    stream->Write(event);
    event.Clear();

    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    skeleton.mutable_source_meta()->set_title("The Book");
    for (const auto* href : {"OPS/ch01.xhtml", "OPS/ch02.xhtml", "OPS/plate.svg"}) {
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(skeleton.groups_size() - 1));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href);
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }
    auto* picture = skeleton.add_pictures();
    picture->set_self_ref("#/pictures/0");
    picture->mutable_parent()->set_ref("#/body");
    picture->mutable_image()->set_mimetype("image/jpeg");
    picture->mutable_image()->set_uri("epub:OPS/images/a.jpg");
    picture->add_source()->mutable_collector()->set_collector("epub");
    skeleton.mutable_body()->add_children()->set_ref("#/pictures/0");
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_epub_book_folds_chapters_and_images() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup(/*rendezvous_count=*/2);
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the book collects: " + outcome.error);
  require(markup.dials().size() == 2,
          "the markup collector is dialed once per XHTML chapter and never for the SVG");
  require(markup.peak_concurrent() == 2,
          "both XHTML chapters fan out to the markup collector concurrently");

  const auto& book = outcome.document;
  require(book.groups_size() == 3 && book.texts_size() == 2 && book.pictures_size() == 2,
          "the book holds the skeleton's groups, both headings, and two pictures");
  require(book.groups(0).children_size() == 2 && book.groups(1).children_size() == 1 &&
              book.groups(2).children_size() == 1,
          "chapter one holds its heading and picture, chapter two its heading, the SVG its "
          "picture");
  require(book.texts(0).section_header().base().text() == "One" &&
              book.texts(0).section_header().base().parent().ref() == "#/groups/0" &&
              book.texts(1).section_header().base().text() == "Two" &&
              book.texts(1).section_header().base().parent().ref() == "#/groups/1",
          "each heading sits under its own chapter group");
  const auto& picture = book.pictures(0);
  require(picture.parent().ref() == "#/groups/0",
          "the image sits in the chapter that references it, not at the body");
  require(picture.image().mimetype() == "image/jpeg" &&
              !picture.image().data().empty() && picture.image().uri().empty(),
          "the image's bytes are held under the manifest's media type, with no URI");
  // The image spine item is a picture of the bytes its chapter event
  // carried; no resource event ever named it.
  const auto& plate = book.pictures(1);
  require(plate.parent().ref() == "#/groups/2" &&
              plate.image().data() == "<svg/>" && plate.image().mimetype() == "image/svg+xml" &&
              plate.image().uri().empty() &&
              plate.source_size() == 1 && plate.source(0).collector().collector() == "epub",
          "the image spine item becomes its chapter's picture, inlined from the chapter event");
  require(book.body().children_size() == 3,
          "the body lists the three chapter groups and no orphaned picture");
  require(book.source_meta().title() == "The Book",
          "a chapter's page title never overrides the book's");
  for (const auto& warning : outcome.warnings) {
    require(!warning.message.contains("OPS/plate.svg"), "the image spine item folds cleanly: " + warning.message);
  }
}

// The chapters and images are decompressed archive entries: past the
// stream's byte cap the call is cancelled and the leg fails, instead of
// buffering whatever a small book inflates to.
void verify_epub_book_stream_has_a_byte_cap() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome =
      grparse::collect_epub_book(epub_server.channel(), markup_server.channel(),
                                 "PK\x03\x04zip", grparse::kNoCollectorDeadline, {}, 32);
  require(!outcome.success && outcome.code == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              outcome.error.contains("32 bytes"),
          "a book past the cap fails as resource exhaustion: " + outcome.error);
  require(markup.dials().empty(), "nothing past the cap is folded");
}

namespace {

// Streams a book the way grpc-epub does, one chapter event per inflated
// entry with a pause between them, and holds its document event back until
// the markup fake has seen a dial (or a few seconds have passed), recording
// which came first. A coordinator that buffers the whole stream before it
// dials never lets a dial in before the document event.
class PacedBookEpubService final : public epubv1::EpubParseService::Service {
 public:
  explicit PacedBookEpubService(HtmlMarkupService* markup) : markup_(markup) {}

  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    for (int index = 0; index < 3; ++index) {
      const std::string href = "OPS/ch0" + std::to_string(index + 1) + ".xhtml";
      auto* chapter = event.mutable_chapter();
      chapter->set_spine_index(static_cast<uint32_t>(index));
      chapter->set_href(href);
      chapter->set_media_type("application/xhtml+xml");
      chapter->set_content("<html><body><h1>Paced " + std::to_string(index + 1) +
                           "</h1></body></html>");
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href);
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    dialed_before_document_.store(markup_->wait_for_dials(1, std::chrono::seconds(3)));
    document_written_at_.store(std::chrono::steady_clock::now());
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }

  bool dialed_before_document() const { return dialed_before_document_.load(); }
  std::chrono::steady_clock::time_point document_written_at() const {
    return document_written_at_.load();
  }

 private:
  HtmlMarkupService* markup_;
  std::atomic<bool> dialed_before_document_{false};
  std::atomic<std::chrono::steady_clock::time_point> document_written_at_{};
};

}  // namespace

// The markup dials run while the epub stream is still in flight: the first
// chapter is dialed before grpc-epub has written its document event, and
// the book still folds every chapter once the stream ends.
void verify_epub_book_dials_chapters_while_the_stream_is_in_flight() {
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  PacedBookEpubService epub(&markup);
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the paced book collects: " + outcome.error);
  require(epub.dialed_before_document(),
          "the first chapter is dialed before the epub stream writes its document event");
  const auto dial_times = markup.dial_times();
  require(dial_times.size() == 3, "every XHTML chapter is dialed once");
  require(dial_times.front() < epub.document_written_at(),
          "the first markup dial starts before the epub stream finishes");
  require(outcome.document.texts_size() == 3 &&
              outcome.document.texts(0).section_header().base().text() == "Paced 1" &&
              outcome.document.texts(2).section_header().base().text() == "Paced 3",
          "the chapters still fold into the book");
}

namespace {

// A longer book with an image spine item and a non-XHTML item between its
// chapters, whose markup dials finish in reverse order (the first chapter's
// is held longest): the fold still reads the chapters in spine order, each
// heading under its own group, exactly as when the dials ran one by one
// after the stream.
class LongBookEpubService final : public epubv1::EpubParseService::Service {
 public:
  static constexpr int kItems = 12;
  static constexpr int kImageItem = 4;
  static constexpr int kStyleItem = 7;

  static std::string href(int index) {
    if (index == kImageItem) return "OPS/plate.svg";
    if (index == kStyleItem) return "OPS/notes.txt";
    return "OPS/ch" + std::to_string(index) + ".xhtml";
  }

  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    for (int index = 0; index < kItems; ++index) {
      auto* chapter = event.mutable_chapter();
      chapter->set_spine_index(static_cast<uint32_t>(index));
      chapter->set_href(href(index));
      if (index == kImageItem) {
        chapter->set_media_type("image/svg+xml");
        chapter->set_content("<svg/>");
      } else if (index == kStyleItem) {
        chapter->set_media_type("text/plain");
        chapter->set_content("not a chapter");
      } else {
        chapter->set_media_type("application/xhtml+xml");
        chapter->set_content("<html><body><h1>Chapter " + std::to_string(index) +
                             "</h1></body></html>");
      }
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href(index));
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(kItems);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_epub_book_folds_chapters_in_spine_order() {
  // Chapter n is held (kItems - n) x 15 ms: the earliest chapters answer last.
  HtmlMarkupService markup(0, [](const std::string& bytes) {
    const size_t at = bytes.find("Chapter ");
    const int index = at == std::string::npos ? 0 : std::stoi(bytes.substr(at + 8));
    return std::chrono::milliseconds((LongBookEpubService::kItems - index) * 15);
  });
  ServerFixture markup_server(&markup);
  LongBookEpubService epub;
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the long book collects: " + outcome.error);
  require(markup.dials().size() == LongBookEpubService::kItems - 2,
          "every XHTML chapter is dialed once, the image and the text item never");
  const auto& book = outcome.document;
  require(book.groups_size() == LongBookEpubService::kItems,
          "the skeleton's groups are all there");
  require(book.texts_size() == LongBookEpubService::kItems - 2,
          "one heading per XHTML chapter");
  int text = 0;
  for (int index = 0; index < LongBookEpubService::kItems; ++index) {
    const auto& group = book.groups(index);
    if (index == LongBookEpubService::kStyleItem) {
      require(group.children_size() == 0, "the non-XHTML item's group stays empty");
      continue;
    }
    require(group.children_size() == 1, "each chapter group holds its one item");
    if (index == LongBookEpubService::kImageItem) {
      require(group.children(0).ref() == "#/pictures/0",
              "the image spine item becomes its group's picture");
      continue;
    }
    const auto& header = book.texts(text).section_header().base();
    require(header.text() == "Chapter " + std::to_string(index),
            "the headings follow the spine, not the order the dials finished: #/texts/" +
                std::to_string(text) + " is '" + header.text() + "'");
    require(header.parent().ref() == group.self_ref() &&
                group.children(0).ref() == header.self_ref(),
            "each heading sits under its own chapter's group");
    ++text;
  }
  int not_xhtml = 0;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("OPS/notes.txt") && warning.message.contains("is not XHTML")) ++not_xhtml;
    require(!warning.message.contains("were not parsed"), "no chapter was cut: " + warning.message);
  }
  require(not_xhtml == 1, "the non-XHTML item is reported once");
}

void verify_epub_book_without_markup_keeps_the_skeleton() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(), nullptr, "PK\x03\x04zip");
  require(outcome.success, "the skeleton still collects without markup: " + outcome.error);
  require(outcome.document.texts_size() == 0 && outcome.document.groups_size() == 3,
          "the chapter groups stay empty");
  require(outcome.document.pictures(0).image().uri() == "epub:OPS/images/a.jpg",
          "without the fold the picture keeps its reference");
  bool named = false;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("GRPARSE_MARKUP_TARGET")) named = true;
  }
  require(named, "the degradation names the variable that would fix it");
}

namespace {

// Succeeds only when the client forwarded emit_document, the format hint the
// caller's filename resolves to, and the payload bytes.
class FakeMarkupService final : public markupv1::MarkupParseService::Service {
 public:
  grpc::Status ParseMarkup(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse,
                               markupv1::ParseMarkupRequest>* stream) override {
    markupv1::ParseMarkupRequest request;
    markupv1::MarkupFormat format = markupv1::MARKUP_FORMAT_UNSPECIFIED;
    bool emit_document = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        format = request.options().format();
        emit_document = request.options().emit_document();
      } else {
        bytes += request.chunk();
      }
    }
    if (format != markupv1::MARKUP_FORMAT_MARKDOWN || !emit_document ||
        bytes.empty()) {
      return grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          "fake markup expects the markdown hint, emit_document, and bytes");
    }
    markupv1::ParseMarkupResponse event;
    *event.mutable_document() = canned_document("markup");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(markupv1::WARNING_CODE_EMBEDDED_HTML_FLATTENED);
    warning->set_message("raw <div> flattened");
    warning->set_count(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_markup_forwards_hint_and_collects() {
  FakeMarkupService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_markup_document(
      server.channel(), "notes.md", "", "# Title\n\nBody.\n");
  require(outcome.success, "markup collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from markup",
          "the markup Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "WARNING_CODE_EMBEDDED_HTML_FLATTENED: raw <div> flattened (x3)",
          "markup warnings flatten with code and count");
}

void verify_epub_book_survives_a_failing_chapter() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  FakeMarkupService markdown_only;  // rejects the HTML hint
  ServerFixture markup_server(&markdown_only);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "a chapter the markup collector rejects never sinks the book");
  require(outcome.document.texts_size() == 0, "the rejected chapters contribute nothing");
  int reported = 0;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("could not be parsed by the markup collector")) reported++;
  }
  require(reported == 2, "each rejected chapter is reported");
}

namespace {

// A book whose first chapter shows a picture of nine bytes and whose second
// shows one past the cap. Like grpc-epub, it does not send a resource larger
// than the call asked for and warns of it; without that option it sends all.
class LargeImageEpubService final : public epubv1::EpubParseService::Service {
 public:
  static constexpr size_t kLargeSize = grparse::kEpubInlineImageCap + 1;

  // With `list_full` the trailer only counts the warning, the way grpc-epub
  // does once its list has no more room.
  explicit LargeImageEpubService(bool list_full = false) : list_full_(list_full) {}

  uint64_t asked_for() const { return asked_for_.load(); }

  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
      if (request.has_options()) asked_for_.store(request.options().max_resource_bytes());
    }
    const uint64_t limit = asked_for_.load();
    const std::pair<std::string, size_t> images[] = {{"small.jpg", 9}, {"large.tif", kLargeSize}};
    epubv1::ParseEpubResponse event;
    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    for (const auto& [name, size] : images) {
      const int index = skeleton.groups_size();
      const std::string href = "OPS/ch0" + std::to_string(index + 1) + ".xhtml";
      auto* chapter = event.mutable_chapter();
      chapter->set_href(href);
      chapter->set_spine_index(static_cast<uint32_t>(index));
      chapter->set_media_type("application/xhtml+xml");
      chapter->set_content("<html><body><h1>One</h1><img src=\"" + name + "\"/></body></html>");
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href);
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }

    epubv1::ParseEpubResponse trailer;
    trailer.mutable_status()->set_chapters_emitted(2);
    for (const auto& [name, size] : images) {
      const std::string href = "OPS/" + name;
      if (limit != 0 && size > limit && list_full_) {
        trailer.mutable_status()->set_warnings_dropped(1);
        continue;
      }
      if (limit != 0 && size > limit) {
        auto* warning = trailer.mutable_status()->add_warnings();
        warning->set_code(epubv1::PARSE_WARNING_CODE_RESOURCE_TOO_LARGE);
        warning->set_message("it is too large");
        warning->set_href(href);
        continue;
      }
      auto* image = event.mutable_resource();
      image->set_href(href);
      image->set_media_type("image/x-test");
      image->set_kind(epubv1::RESOURCE_KIND_IMAGE);
      image->set_content(std::string(size, 'I'));
      stream->Write(event);
      event.Clear();
    }
    *event.mutable_document() = skeleton;
    stream->Write(event);
    stream->Write(trailer);
    return grpc::Status::OK;
  }

 private:
  const bool list_full_;
  std::atomic<uint64_t> asked_for_{0};
};

}  // namespace

// An image that the fold would not inline is not fetched: the picture keeps
// its reference, and one warning says why.
void verify_epub_book_leaves_out_images_too_large_to_inline() {
  LargeImageEpubService epub;
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the book collects: " + outcome.error);
  require(epub.asked_for() == grparse::kEpubInlineImageCap,
          "the epub service is asked for no image past the inline cap");
  const auto& book = outcome.document;
  require(book.pictures_size() == 2, "both pictures are in the book");
  require(book.pictures(0).image().data() == std::string(9, 'I') &&
              book.pictures(0).image().uri().empty(),
          "the small image is inlined");
  require(book.pictures(1).image().uri() == "epub:OPS/large.tif" &&
              !book.pictures(1).image().has_data(),
          "the large image keeps its reference");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_RESOURCE_TOO_LARGE: it is too large (OPS/large.tif)",
          "one warning names the image that was left out");
}

// The epub service names only so many of the things it left out and counts the
// rest. The count is passed on, and an image without bytes then says that it
// may be one of those, not only that it never came.
void verify_epub_book_says_when_the_warning_list_was_full() {
  LargeImageEpubService epub(/*list_full=*/true);
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the book collects: " + outcome.error);
  require(outcome.document.pictures(1).image().uri() == "epub:OPS/large.tif",
          "the large image keeps its reference");
  require(outcome.warnings.size() == 2, "the count and the image are both reported");
  require(outcome.warnings[0] == "1 more warnings of the epub service are only counted: its list was full",
          "the warnings that were dropped are counted: " + outcome.warnings[0].message);
  require(outcome.warnings[1] ==
              "image 'OPS/large.tif' is referenced but its bytes were not in the stream; one of "
              "the warnings that are only counted may say why",
          "the image points at the full list: " + outcome.warnings[1].message);
}

}  // namespace document_collectors_test
