// A vlm-convert peer that works on several pages at once answers them as
// they finish. The VLM leg must lay the document out by page, not by the
// order of completion: body, arenas, exports, generation traces and warnings.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "grparse/document_render.h"
#include "grparse/in_page_order.h"
#include "grparse/vlm_convert.h"
#include "../src/conversion_outputs.h"
#include "support/check.h"

namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace vlmv1 = ai::pipestream::vlm::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse_test::require;

// ---- InPageOrder on its own --------------------------------------------------

struct Released {
  std::vector<int> pages;
  std::vector<std::string> values;
  auto sink() {
    return [this](int page_no, std::string value) {
      pages.push_back(page_no);
      values.push_back(std::move(value));
    };
  }
};

void verify_answers_in_order_pass_straight_through() {
  grparse::InPageOrder<std::string> order(1);
  Released released;
  order.settle(1, "a", released.sink());
  require(released.pages == std::vector<int>{1} && order.held() == 0,
          "the expected page is handed out at once");
  order.settle(2, "b", released.sink());
  order.settle(3, "c", released.sink());
  require(released.pages == std::vector<int>{1, 2, 3} &&
              released.values == std::vector<std::string>{"a", "b", "c"} &&
              order.next_page() == 4,
          "in-order answers are never held");
}

void verify_a_late_page_releases_the_run_behind_it() {
  grparse::InPageOrder<std::string> order(1);
  Released released;
  order.settle(3, "c", released.sink());
  order.settle(2, "b", released.sink());
  order.settle(5, "e", released.sink());
  require(released.pages.empty() && order.held() == 3 && order.next_page() == 1,
          "nothing is handed out while page 1 is open");
  order.settle(1, "a", released.sink());
  require(released.pages == std::vector<int>{1, 2, 3} && order.held() == 1 &&
              order.next_page() == 4,
          "page 1 releases the contiguous run and stops at the gap before 5");
  order.settle(4, "d", released.sink());
  require(released.pages == std::vector<int>{1, 2, 3, 4, 5} &&
              released.values == std::vector<std::string>{"a", "b", "c", "d", "e"},
          "the gap closing releases the rest, ascending");
}

void verify_a_page_with_nothing_to_hand_out_moves_the_order_on() {
  grparse::InPageOrder<std::string> order(1);
  Released released;
  order.settle(2, "b", released.sink());
  order.settle(1, std::nullopt, released.sink());
  require(released.pages == std::vector<int>{2} && order.held() == 0 && order.next_page() == 3,
          "a failed page 1 does not hold page 2 back, and hands nothing out itself");
}

void verify_flush_hands_out_what_a_missing_page_held_back() {
  grparse::InPageOrder<std::string> order(4);
  Released released;
  order.settle(7, "g", released.sink());
  order.settle(5, "e", released.sink());
  order.settle(9, std::nullopt, released.sink());
  require(released.pages.empty() && order.held() == 3,
          "a span that starts at page 4 waits for page 4");
  order.flush(released.sink());
  require(released.pages == std::vector<int>{5, 7} && order.held() == 0 &&
              order.next_page() == 10,
          "flush hands the held pages out ascending and skips the empty one");
  order.flush(released.sink());
  require(released.pages.size() == 2, "a second flush does nothing");
}

// ---- The leg against a peer that answers out of order ------------------------

// Reads every page, then answers in the order the script gives: a page
// document, or a raw page (unmapped text or a failed call).
class OutOfOrderVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  struct Answer {
    uint32_t page_no = 0;
    // Set: the page is answered raw with this text and error.
    std::optional<std::pair<std::string, std::string>> raw;
  };

  explicit OutOfOrderVlmConvertService(std::vector<Answer> answers)
      : answers_(std::move(answers)) {}

  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    uint32_t started = 0;
    while (stream->Read(&request)) {
      if (request.has_page_image()) ++started;
    }
    uint32_t ok = 0;
    uint32_t failed = 0;
    for (const Answer& answer : answers_) {
      vlmv1::ConvertPagesResponse event;
      if (answer.raw.has_value()) {
        auto* raw = event.mutable_page_raw();
        raw->set_page_no(answer.page_no);
        raw->set_text(answer.raw->first);
        raw->set_error(answer.raw->second);
        ++failed;
      } else {
        write_page(answer.page_no, event.mutable_page_document());
        ++ok;
      }
      stream->Write(event);
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(started);
    done.mutable_complete()->set_pages_ok(ok);
    done.mutable_complete()->set_pages_failed(failed);
    stream->Write(done);
    return grpc::Status::OK;
  }

 private:
  // A page of two paragraphs under the body, numbered from zero the way
  // every page fragment is, with one warning of its own.
  static void write_page(uint32_t page_no, vlmv1::PageDocument* page) {
    page->set_page_no(page_no);
    docv1::Document* document = page->mutable_document();
    document->mutable_body()->set_self_ref("#/body");
    for (int line = 0; line < 2; ++line) {
      const std::string ref = "#/texts/" + std::to_string(line);
      auto* base = document->add_texts()->mutable_text()->mutable_base();
      base->set_self_ref(ref);
      base->mutable_parent()->set_ref("#/body");
      base->set_text("page-" + std::to_string(page_no) + (line == 0 ? "-first" : "-second"));
      document->mutable_body()->add_children()->set_ref(ref);
    }
    (*document->mutable_pages())[page_no].set_page_no(page_no);
    auto* warning = page->add_warnings();
    warning->set_code(vlmv1::PAGE_WARNING_CODE_TABLE_TRUNCATED);
    warning->set_message("cut on page " + std::to_string(page_no));
  }

  const std::vector<Answer> answers_;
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
std::shared_ptr<const std::string> pages_tiff(int count) {
  std::vector<cv::Mat> pages;
  for (int index = 0; index < count; ++index) {
    pages.emplace_back(16, 12, CV_8UC3, cv::Scalar(index + 1, 2, 3));
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()),
                                             tiff.size());
}

struct Converted {
  grparse::VlmConvertReport report;
  docv1::Document document;
};

Converted convert_against(std::vector<OutOfOrderVlmConvertService::Answer> answers, int pages) {
  OutOfOrderVlmConvertService peer(std::move(answers));
  ServerFixture server(&peer);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  Converted result;
  result.document.mutable_body()->set_self_ref("#/body");
  result.report = grparse::convert_vlm_pages(server.channel(), options, pages_tiff(pages),
                                             /*pdf=*/false, &result.document);
  return result;
}

// The text of every paragraph in the texts arena, in arena order.
std::vector<std::string> arena_texts(const docv1::Document& document) {
  std::vector<std::string> texts;
  for (const auto& item : document.texts()) texts.push_back(item.text().base().text());
  return texts;
}

// The text of every item the body lists, in the body's order, each child
// resolved through its ref into the texts arena.
std::vector<std::string> body_texts(const docv1::Document& document) {
  std::vector<std::string> texts;
  const std::string prefix = "#/texts/";
  for (const docv1::RefItem& child : document.body().children()) {
    require(child.ref().starts_with(prefix), "a body child names a text: " + child.ref());
    const int index = std::stoi(child.ref().substr(prefix.size()));
    require(index >= 0 && index < document.texts_size(),
            "a body child resolves inside the arena: " + child.ref());
    const auto& base = document.texts(index).text().base();
    require(base.self_ref() == child.ref(), "the arena item carries the ref the body names");
    texts.push_back(base.text());
  }
  return texts;
}

std::vector<std::string> page_lines(std::initializer_list<int> pages) {
  std::vector<std::string> lines;
  for (const int page_no : pages) {
    lines.push_back("page-" + std::to_string(page_no) + "-first");
    lines.push_back("page-" + std::to_string(page_no) + "-second");
  }
  return lines;
}

// True when every line of `lines` occurs in `text`, each after the one before.
bool reads_in_order(const std::string& text, const std::vector<std::string>& lines) {
  std::size_t from = 0;
  for (const std::string& line : lines) {
    const std::size_t at = text.find(line, from);
    if (at == std::string::npos) return false;
    from = at + line.size();
  }
  return true;
}

std::string joined(const std::vector<std::string>& lines) {
  std::string all;
  for (const std::string& line : lines) all += (all.empty() ? "" : ", ") + line;
  return all;
}

// Five pages answered 3, 1, 5, 2, 4, the way a peer running several pages at
// once finishes them.
void verify_out_of_order_answers_build_the_document_in_page_order() {
  const Converted convert =
      convert_against({{.page_no = 3, .raw = {}},
                       {.page_no = 1, .raw = {}},
                       {.page_no = 5, .raw = {}},
                       {.page_no = 2, .raw = {}},
                       {.page_no = 4, .raw = {}}},
                      5);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_sent == 5 && report.pages_ok == 5,
          "five pages convert: " + report.error);
  const std::vector<std::string> expected = page_lines({1, 2, 3, 4, 5});
  require(arena_texts(convert.document) == expected,
          "the texts arena is in page order: " + joined(arena_texts(convert.document)));
  require(body_texts(convert.document) == expected,
          "the body lists the pages in page order: " + joined(body_texts(convert.document)));

  parsev1::DocumentExports exports;
  grparse::render_exports(parsev1::ConvertDocumentOptions{}, convert.document, &exports);
  require(reads_in_order(exports.text(), expected),
          "the text export reads in page order: " + exports.text());
  require(reads_in_order(grparse::render_markdown(convert.document), expected),
          "the Markdown export reads in page order");

  require(report.pages.size() == 5, "every sent page has an outcome");
  for (int index = 0; index < 5; ++index) {
    require(report.pages[index].page_no == index + 1 &&
                report.pages[index].status == grparse::VlmPageStatus::kOk,
            "outcomes are listed by page");
  }
  require(report.warnings.size() == 5, "each page's own warning is reported");
  for (int index = 0; index < 5; ++index) {
    require(report.warnings[index].page_no == index + 1 &&
                report.warnings[index].message.contains("cut on page " +
                                                        std::to_string(index + 1)),
            "the pages' warnings are reported by page, not by arrival: " +
                report.warnings[index].message);
  }
}

// Page 2 is never answered: what arrived behind it must still land, in page
// order, and page 2 is reported missing.
void verify_pages_behind_an_unanswered_page_still_land_in_order() {
  const Converted convert = convert_against(
      {{.page_no = 4, .raw = {}}, {.page_no = 3, .raw = {}}, {.page_no = 1, .raw = {}}}, 4);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_sent == 4 && report.pages_ok == 3,
          "three of four pages convert: " + report.error);
  require(arena_texts(convert.document) == page_lines({1, 3, 4}) &&
              body_texts(convert.document) == page_lines({1, 3, 4}),
          "pages 3 and 4 follow page 1 though page 2 never came: " +
              joined(body_texts(convert.document)));
  bool unanswered = false;
  for (const grparse::Warning& warning : report.warnings) {
    if (warning.code == docv1::WARNING_CODE_PAGE_UNANSWERED) {
      require(warning.page_no == 2, "the unanswered page is named");
      unanswered = true;
    }
  }
  require(unanswered, "page 2 is reported unanswered");
}

// Raw pages arrive out of order too: their generation traces go by page, and
// a failed call (no text) does not hold the pages after it back.
void verify_raw_pages_keep_page_order() {
  const Converted convert = convert_against(
      {{.page_no = 4, .raw = std::pair<std::string, std::string>{"<doctag>four", "unbalanced"}},
       {.page_no = 3, .raw = {}},
       {.page_no = 1, .raw = std::pair<std::string, std::string>{"<doctag>one", "unbalanced"}},
       {.page_no = 5, .raw = {}},
       {.page_no = 2, .raw = std::pair<std::string, std::string>{"", "endpoint HTTP 503"}}},
      5);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_ok == 2 && report.pages_failed == 3,
          "two pages convert beside three raw ones: " + report.error);
  require(body_texts(convert.document) == page_lines({3, 5}),
          "the converted pages are in page order: " + joined(body_texts(convert.document)));
  require(convert.document.generation_traces_size() == 2 &&
              convert.document.generation_traces(0).page_no() == 1 &&
              convert.document.generation_traces(0).text() == "<doctag>one" &&
              convert.document.generation_traces(1).page_no() == 4 &&
              convert.document.generation_traces(1).text() == "<doctag>four",
          "the unmapped pages' traces are in page order");
  std::vector<int> warned;
  for (const grparse::Warning& warning : report.warnings) {
    warned.push_back(warning.page_no.value_or(0));
  }
  require(warned == std::vector<int>{1, 2, 3, 4, 5},
          "one warning a page (three raw, two cut), reported by page");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("vlm-page-order-test", "all checks passed", {
      verify_answers_in_order_pass_straight_through,
      verify_a_late_page_releases_the_run_behind_it,
      verify_a_page_with_nothing_to_hand_out_moves_the_order_on,
      verify_flush_hands_out_what_a_missing_page_held_back,
      verify_out_of_order_answers_build_the_document_in_page_order,
      verify_pages_behind_an_unanswered_page_still_land_in_order,
      verify_raw_pages_keep_page_order,
  });
}
