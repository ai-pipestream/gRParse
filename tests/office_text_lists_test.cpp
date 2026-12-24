// The list items of a text document: each run of them in the body is one
// LIST group, in its place between the paragraphs. Each case is a worker's
// event stream, read by the collector client.

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.grpc.pb.h"
#include "grparse/docling_map.h"
#include "grparse/document_render.h"
#include "grparse/office_collector.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

struct Line {
  std::string text;
  int list_level = -1;
  std::string label = {};
  bool numbered = false;
  int list = 0;
};

constexpr int kLineTwips = 400;

// Sends one page of 12000x16000 twips with the lines on it, one every 400
// twips, and its render at 20 twips to the pixel.
class LinesService final : public officev1::OfficeRenderService::Service {
 public:
  explicit LinesService(std::vector<Line> lines) : lines_(std::move(lines)) {}

  grpc::Status StreamPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<officev1::StreamPagesResponse,
                               officev1::StreamPagesRequest>* stream) override {
    officev1::StreamPagesRequest request;
    while (stream->Read(&request)) {
    }
    write_document(stream);
    return grpc::Status::OK;
  }

 private:
  void write_document(grpc::ServerReaderWriter<officev1::StreamPagesResponse,
                                               officev1::StreamPagesRequest>* stream) const;

  std::vector<Line> lines_;
};

void LinesService::write_document(
    grpc::ServerReaderWriter<officev1::StreamPagesResponse,
                             officev1::StreamPagesRequest>* stream) const {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_type("text");
  info->set_page_count(1);
  info->add_page_rects()->set_width_twips(12000);
  info->mutable_page_rects(0)->set_height_twips(16000);
  stream->Write(event);
  std::vector<unsigned char> png;
  require(cv::imencode(".png", cv::Mat(800, 600, CV_8UC3, cv::Scalar::all(255)), png), "the page encodes");
  event.Clear();
  officev1::PageImage* image = event.mutable_page_image();
  image->set_width_px(600);
  image->set_height_px(800);
  image->set_dpi(72);
  image->set_png(std::string(png.begin(), png.end()));
  stream->Write(event);
  long long offset = 0;
  long long y = kLineTwips;
  for (const Line& line : lines_) {
    event.Clear();
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_list_level(line.list_level);
    paragraph->set_list_label(line.label);
    paragraph->set_list_numbered(line.numbered);
    paragraph->set_list_number(line.list);
    paragraph->set_char_offset(offset);
    paragraph->mutable_start()->set_x(1000);
    paragraph->mutable_start()->set_y(y);
    paragraph->mutable_end()->set_x(9000);
    paragraph->mutable_end()->set_y(y + 280);
    officev1::TextRun* run = paragraph->add_runs();
    run->set_text(line.text);
    run->set_char_length(static_cast<long long>(line.text.size()));
    run->set_highlight_rgb(-1);
    offset += static_cast<long long>(line.text.size()) + 1;
    y += kLineTwips;
    stream->Write(event);
  }
  event.Clear();
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  stream->Write(event);
}

// Finds one figure, as tall as a line, where the line of this number is.
class FigureAtLine final : public grparse::RegionDetector {
 public:
  explicit FigureAtLine(int line) : top_(line * kLineTwips / 20) {}
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    grparse::LayoutRegion region;
    region.label = "picture";
    region.left = 50;
    region.top = top_;
    region.right = 450;
    region.bottom = top_ + 14;
    return {region};
  }

 private:
  int top_;
};

docv1::Document fold(const std::vector<Line>& lines, grparse::RegionDetector* detector = nullptr) {
  LinesService service(lines);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  require(server != nullptr, "the fake office server starts");
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = detector;
  const grparse::CollectorOutcome outcome = grparse::collect_office_document(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()),
      "doc-1", "lines.docx", "", "bytes", enrichment);
  server->Shutdown();
  require(outcome.success, "the document is read: " + outcome.error);
  require(grparse::docling_integrity_errors(outcome.document).empty(), "it is well formed");
  return outcome.document;
}

std::vector<std::string> refs(const google::protobuf::RepeatedPtrField<docv1::RefItem>& children) {
  std::vector<std::string> out;
  for (const docv1::RefItem& child : children) out.push_back(child.ref());
  return out;
}

void verify_each_run_of_list_items_is_one_list() {
  const docv1::Document document =
      fold({{"first", 0}, {"nested", 1}, {"second", 0}, {"between"}, {"alone", 0}});
  require_equal(document.groups_size(), 3, "two runs of items, and a list in the first");
  require(refs(document.body().children()) ==
              std::vector<std::string>{"#/groups/0", "#/texts/3", "#/groups/2"},
          "each list stands where its items stood");
  require(refs(document.groups(0).children()) == std::vector<std::string>{"#/texts/0", "#/texts/2"},
          "a run of items is one list");
  require(refs(document.groups(1).children()) == std::vector<std::string>{"#/texts/1"}, "the nested item has a list");
  require(document.groups(1).parent().ref() == "#/texts/0" &&
              refs(document.texts(0).list_item().base().children()) == std::vector<std::string>{"#/groups/1"},
          "the nested list is under the item before it");
  require(refs(document.groups(2).children()) == std::vector<std::string>{"#/texts/4"},
          "one item is a list");
  for (const docv1::GroupItem& group : document.groups()) {
    require(group.label() == docv1::GROUP_LABEL_LIST, "the group is a list");
  }
  require_equal(document.texts(2).list_item().base().parent().ref(), std::string("#/groups/0"),
                "an item names its list");
}

// The page as Markdown shows it: labels, depth, and where a list ends.
void verify_labels_and_depth_reach_the_markdown() {
  const docv1::Document document = fold({{"one", 0, "1.", true, 1},
                                         {"dot", 1, "•", false, 2},
                                         {"deep", 3, "i)", true, 2},
                                         {"ring", 1, "o", false, 2},
                                         {"two", 0, "2.", true, 1},
                                         {"again", 0, "1.", true, 3},
                                         {"star", 0, "★", false, 4}});
  const docv1::ListItem& first = document.texts(0).list_item();
  require(first.enumerated() && first.marker() == "1.", "a number is a marker that counts");
  require(!document.texts(1).list_item().enumerated() && document.texts(1).list_item().marker() == "•",
          "a bullet is a marker that does not");
  require_equal(document.body().children_size(), 3, "a list that starts again, and one in bullets, are lists of their own");
  require_equal(grparse::render_markdown(document), std::string(R"(1. one
    - dot
        - i) deep
    - ring
2. two

1. again

- star)"),
                "the Markdown");
}

// No export may lose an item or move it.
void verify_every_export_has_all_items_in_order() {
  const std::vector<std::string> words = {"fruit", "apple", "pear", "seeds", "talk", "roots"};
  const docv1::Document document = fold({{words[0], 0, "1.", true, 1},
                                         {words[1], 1, "a)", true, 1},
                                         {words[2], 1, "b)", true, 1},
                                         {words[3], 2, "•", false, 2},
                                         {words[4], 1, "•", false, 2},
                                         {words[5], 0, "2.", true, 1}});
  const std::vector<std::pair<std::string, std::string>> exports = {
      {"Markdown", grparse::render_markdown(document)},   {"HTML", grparse::render_html(document)},
      {"HTML by page", grparse::render_html_split_page(document)},
      {"DocTags", grparse::render_doctags(document)},     {"LaTeX", grparse::render_latex(document)},
      {"Google Docs", grparse::render_gdocs_json(document)}, {"DocLang", grparse::render_doclang(document)}};
  for (const auto& [name, text] : exports) {
    std::size_t at = 0;
    for (const std::string& word : words) {
      at = text.find(word, at);
      require(at != std::string::npos, name + " has no " + word + " in its place: " + text);
    }
  }
}

// Every export shows an item with the number of the page, after a sublist and
// where the list goes on after a paragraph.
void verify_the_printed_numbers_reach_the_exports() {
  const docv1::Document document = fold({{"fruit", 0, "1.", true, 1},
                                         {"apple", 1, "a)", true, 1},
                                         {"roots", 0, "2.", true, 1},
                                         {"on", 1, "3.", true, 2},
                                         {"more", 1, "4.", true, 2},
                                         {"between"},
                                         {"nuts", 0, "100.", true, 1},
                                         {"wal", 1, "o", false, 5},
                                         {"nut", 2, "ii.", true, 6}});
  require_equal(grparse::render_markdown(document), std::string(R"(1. fruit
    - a) apple
2. roots

    3. on
    4. more

between

100. nuts
     - wal
         - ii. nut)"),
                "the Markdown");
  const std::string html = grparse::render_html(document);
  for (const char* part :
       {"<ol><li>fruit<ol><li style=\"list-style-type: 'a) '\">apple</li></ol></li>"
        "<li>roots<ol><li value=\"3\">on</li><li>more</li></ol></li></ol>",
        "<ol><li value=\"100\">nuts<ul><li>wal<ol><li style=\"list-style-type: 'ii. '\">nut</li></ol></li></ul></li></ol>"}) {
    require(html.contains(part), std::string("the HTML has no ") + part + ": " + html);
  }
  const std::string latex = grparse::render_latex(document);
  for (const char* part : {"\\item fruit", "\\item[{a)}] apple", "\\item roots", "\\item[{3.}] on", "\\item[{4.}] more", "\\item[{100.}] nuts"}) {
    require(latex.contains(part), std::string("the LaTeX has no ") + part + ": " + latex);
  }
  require(grparse::render_doclang(document).contains("ordinal=\"100\""), "the DocLang has the number");
  require(grparse::render_gdocs_json(document).contains("\"startNumber\": 100"), "Google Docs starts at the number: " + grparse::render_gdocs_json(document));
}

// Markup collectors send the markers as typed: they are no labels to show where
// they repeat or are only signs.
void verify_typed_markers_count_on() {
  const auto list = [](const std::vector<std::string>& markers) {
    docv1::Document document = grparse_test::base_document("typed");
    const std::string group = grparse_test::add_group(&document, "#/body", docv1::GROUP_LABEL_ORDERED_LIST);
    for (const std::string& marker : markers) {
      grparse_test::add_text(&document, group, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "x", 0, true);
      document.mutable_texts(document.texts_size() - 1)->mutable_list_item()->set_marker(marker);
    }
    return document;
  };
  const std::string counted = "<ol><li>x</li><li>x</li></ol>";
  for (const std::vector<std::string>& markers :
       {std::vector<std::string>{"1.", "1."}, {"1)", "1)"}, {".", "."}, {"-", "-"}, {"", ""}}) {
    const docv1::Document document = list(markers);
    require(grparse::render_html(document).contains(counted), markers[0] + " counts on in HTML: " + grparse::render_html(document));
    require(grparse::render_latex(document).contains("\\item x\n\\item x"), markers[0] + " counts on in LaTeX");
    require(grparse::render_doclang(document).contains("ordinal=\"2\""), markers[0] + " counts on in DocLang");
  }
  require(grparse::render_html(list({"3.", "3."})).contains("<ol><li value=\"3\">x</li><li>x</li></ol>"),
          "the first number starts the count");
  require(grparse::render_html(list({"0.", "0.", "0."})).contains("<ol><li value=\"0\">x</li><li>x</li><li>x</li></ol>"),
          "zero starts the count once");
  require(grparse::render_doclang(list({"0.", "0.", "0."})).contains("ordinal=\"2\""), "in DocLang too");
  require(grparse::render_html(list({"一、", "二、"})).contains("'二、 '"), "a sign of another script is a label");
  require(grparse::render_doclang(list({"2147483647."})).contains("ordinal=\"1\""), "no number of ten digits");
}

// Two lists at one depth keep their own kind and first number.
void verify_lists_of_one_depth_are_two_in_google_docs() {
  const std::string json = grparse::render_gdocs_json(fold({{"a", 0, "1.", true, 1}, {"dot", 1, "•", false, 2},
                                                            {"b", 0, "2.", true, 1}, {"five", 1, "5.", true, 3},
                                                            {"c", 0, "3.", true, 1}, {"dot", 1, "•", false, 2}}));
  require(json.contains("kix.list1") && !json.contains("kix.list2\": {") && json.contains("\"startNumber\": 5"),
          "a list of numbers after one of bullets: " + json);
}

// A list that starts again after one item is another list, though its number is
// the same, and keeps its labels.
void verify_a_restart_after_one_item() {
  const docv1::Document document = fold({{"top", 0, "1.", true, 1}, {"p", 1, "a)", true, 1}, {"q", 1, "a)", true, 1},
                                         {"r", 1, "b)", true, 1}});
  require(grparse::render_html(document).contains(
              "top<ol><li style=\"list-style-type: 'a) '\">p</li></ol><ol><li style=\"list-style-type: 'a) '\">q</li>"),
          "two lists under the item: " + grparse::render_html(document));
  require(grparse::render_gdocs_json(document).contains("kix.list1"), "two in Google Docs");
}

// A label of its own does not move LaTeX's count on.
void verify_latex_counts_on_after_a_label() {
  const std::string latex = grparse::render_latex(
      fold({{"outer", 0, "1.", true, 1}, {"first", 1, "1.", true, 1}, {"second", 1, "", true, 1}, {"last", 0, "2.", true, 1}}));
  require(latex.contains("\\item[{1.}] first\n\\item[{2.}] second") && latex.contains("\\item last"), latex);
}

// LaTeX nests four lists and refuses a fifth.
void verify_a_deep_list_stays_in_what_latex_nests() {
  const docv1::Document document = fold({{"a", 0, "1.", true, 1}, {"b", 1, "1.", true, 1}, {"c", 2, "1.", true, 1},
                                         {"d", 3, "1.", true, 1}, {"e", 4, "1.", true, 1}, {"f", 5, "•", false, 2},
                                         {"g", 0, "2.", true, 1}});
  const std::string latex = grparse::render_latex(document);
  int deepest = 0;
  int depth = 0;
  for (std::size_t at = 0; (at = latex.find('\\', at)) != std::string::npos; ++at) {
    if (latex.compare(at, 12, "\\begin{enume") == 0 || latex.compare(at, 12, "\\begin{itemi") == 0) deepest = std::max(deepest, ++depth);
    if (latex.compare(at, 10, "\\end{enume") == 0 || latex.compare(at, 10, "\\end{itemi") == 0) --depth;
  }
  require_equal(deepest, 4, "four levels: " + latex);
  require(latex.contains("\\item[{1.}] e") && latex.contains("] f") && latex.contains("\\item g"), "all items: " + latex);
}

// A list can start deep, and go up from there.
void verify_a_list_that_starts_deep() {
  const docv1::Document document = fold({{"deep", 2, "a", true, 1}, {"up", 0, "1.", true, 1}});
  require_equal(document.body().children_size(), 2, "nothing stands above the first item");
}

// A figure found on the render between two steps stays between them: a list
// before it and one after it.
void verify_a_figure_between_list_items_stays_there() {
  // The third line is empty: the figure is drawn over it.
  FigureAtLine detector(3);
  const docv1::Document document = fold({{"first", 0}, {"second", 0}, {" "}, {"third", 0}}, &detector);
  require_equal(document.pictures_size(), 1, "the figure is found");
  std::vector<std::string> order;
  for (const docv1::RefItem& child : document.body().children()) {
    if (child.ref() == "#/pictures/0") {
      order.push_back("figure");
      continue;
    }
    for (const docv1::GroupItem& group : document.groups()) {
      if (group.self_ref() == child.ref()) order.push_back("list of " + std::to_string(group.children_size()));
    }
  }
  require(order == std::vector<std::string>{"list of 2", "figure", "list of 1"},
          "the figure is read between the steps it is drawn between");
}

void verify_a_document_without_list_items_has_no_list() {
  const docv1::Document document = fold({{"one"}, {"two"}});
  require_equal(document.groups_size(), 0, "no items, no list");
  require_equal(document.body().children_size(), 2, "the paragraphs stay in the body");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_text_lists_test", "ok", {
      verify_each_run_of_list_items_is_one_list,
      verify_labels_and_depth_reach_the_markdown,
      verify_every_export_has_all_items_in_order,
      verify_the_printed_numbers_reach_the_exports,
      verify_typed_markers_count_on,
      verify_lists_of_one_depth_are_two_in_google_docs,
      verify_a_restart_after_one_item,
      verify_latex_counts_on_after_a_label,
      verify_a_deep_list_stays_in_what_latex_nests,
      verify_a_list_that_starts_deep,
      verify_a_figure_between_list_items_stays_there,
      verify_a_document_without_list_items_has_no_list,
  });
}
