// The list items of a text document: each run of them in the body is one
// LIST group, in its place between the paragraphs. Each case is a hand-built
// collector stream.

#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

struct Line {
  std::string text;
  int list_level = -1;
};

docv1::Document fold(const std::vector<Line>& lines) {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_type("text");
  info->set_page_count(1);
  info->add_page_rects()->set_width_twips(12000);
  info->mutable_page_rects(0)->set_height_twips(16000);
  mapper.consume(event);
  long long offset = 0;
  long long y = 400;
  for (const Line& line : lines) {
    event.Clear();
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_list_level(line.list_level);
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
    y += 400;
    mapper.consume(event);
  }
  event.Clear();
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  mapper.consume(event);
  require(grparse::docling_integrity_errors(mapper.document()).empty(),
          "the fold stays well formed");
  return mapper.document();
}

std::vector<std::string> refs(const google::protobuf::RepeatedPtrField<docv1::RefItem>& children) {
  std::vector<std::string> out;
  for (const docv1::RefItem& child : children) out.push_back(child.ref());
  return out;
}

void verify_each_run_of_list_items_is_one_list() {
  const docv1::Document document =
      fold({{"first", 0}, {"nested", 1}, {"second", 0}, {"between"}, {"alone", 0}});
  require_equal(document.groups_size(), 2, "two runs of items, two lists");
  require(refs(document.body().children()) ==
              std::vector<std::string>{"#/groups/0", "#/texts/3", "#/groups/1"},
          "each list stands where its items stood");
  require(refs(document.groups(0).children()) ==
              std::vector<std::string>{"#/texts/0", "#/texts/1", "#/texts/2"},
          "a run of items is one list, nested ones too");
  require(refs(document.groups(1).children()) == std::vector<std::string>{"#/texts/4"},
          "one item is a list");
  for (const docv1::GroupItem& group : document.groups()) {
    require(group.label() == docv1::GROUP_LABEL_LIST, "the group is a list");
  }
  require_equal(document.texts(1).list_item().base().parent().ref(), std::string("#/groups/0"),
                "an item names its list");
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
      verify_a_document_without_list_items_has_no_list,
  });
}
