// What the runs of a text document say beyond its text: the state of a checkbox
// line, and the looks and links inside a table's cell.

#include <algorithm>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "grparse/document_render.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

officev1::TextRun* add_run(const std::string& text, long long length, officev1::Paragraph* paragraph) {
  officev1::TextRun* run = paragraph->add_runs();
  run->set_text(text);
  run->set_char_length(length);
  run->set_char_offset(-1);
  run->set_highlight_rgb(-1);
  return run;
}

struct Piece {
  std::string text;
  long long length;
  int box = -1;  // The mark of a checkbox: 1 when it is checked, 0 when not.
};

// Adds a body paragraph and moves the offset on.
void add_line(const std::vector<Piece>& pieces, long long* offset, grparse::DoclingMapper* mapper, int list_level = -1,
              float weight = 100) {
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_list_level(list_level);
  paragraph->set_char_offset(*offset);
  for (const Piece& piece : pieces) {
    officev1::TextRun* run = add_run(piece.text, piece.length, paragraph);
    run->set_char_offset(*offset);
    run->set_weight(weight);
    if (piece.box >= 0) run->set_checked(piece.box == 1);
    *offset += piece.length;
  }
  *offset += 1;
  mapper->consume(event);
}

docv1::Document finish(grparse::DoclingMapper* mapper) {
  officev1::StreamPagesResponse end;
  end.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  mapper->consume(end);
  return mapper->take();
}

void verify_checkbox_lines() {
  grparse::DoclingMapper mapper;
  long long offset = 0;
  add_line({{"☒", 1, 1}, {" ", 1}, {" done", 5}}, &offset, &mapper);
  add_line({{"", 0}, {"☐", 1, 0}, {" open", 5}}, &offset, &mapper);
  add_line({{"☐", 1, 0}, {" yes ", 5}, {"☒", 1, 1}, {" no", 3}}, &offset, &mapper);
  add_line({{"say ", 4}, {"☒", 1, 1}}, &offset, &mapper);
  add_line({{"☒", 1, 1}, {" item", 5}}, &offset, &mapper, 0);
  add_line({{"☐", 1, 0}}, &offset, &mapper);
  add_line({{"☒ I", 3, 1}, {" agree", 6, 1}}, &offset, &mapper);  // Words in the control itself.
  add_line({{"☒", 1, 1}, {"☐", 1, 0}, {" both", 5}}, &offset, &mapper);
  add_line({{"☑", 1, 1}, {" bold", 5}}, &offset, &mapper, -1, 150);
  add_line({{"☒", 1, 1}, {"\u00a0wide", 5}}, &offset, &mapper, -1, 150);
  add_line({{"☐", 1, 1}, {" odd", 4}}, &offset, &mapper);
  // Comments on "done" of the first line and on the mark of the second.
  for (const auto& [start, end] : {std::pair(3, 7), std::pair(8, 9)}) {
    officev1::StreamPagesResponse event;
    officev1::Comment* comment = event.mutable_comment();
    comment->set_text("note");
    comment->set_name("note " + std::to_string(start));
    comment->set_char_start(start);
    comment->set_char_end(end);
    mapper.consume(event);
  }
  const docv1::Document document = finish(&mapper);
  const auto expect = [&](int index, docv1::DocItemLabel label, const std::string& text) {
    const docv1::TextItemBase& base = document.texts(index).text().base();
    require(base.label() == label && base.text() == text && base.orig() == text,
            "line " + std::to_string(index) + " reads: " + base.text());
  };
  expect(0, docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED, "☒  done");
  expect(1, docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED, "☐ open");
  expect(2, docv1::DOC_ITEM_LABEL_TEXT, "☐ yes ☒ no");
  expect(3, docv1::DOC_ITEM_LABEL_TEXT, "say ☒");
  require_equal(document.texts(4).list_item().base().text(), std::string("☒ item"), "a list item keeps the mark");
  expect(5, docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED, "☐");
  expect(6, docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED, "☒ I agree");
  expect(7, docv1::DOC_ITEM_LABEL_TEXT, "☒☐ both");
  expect(8, docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED, "☑ bold");
  const auto& done = document.texts(0).text().base().comments();
  require(done.size() == 1 && done[0].range().start() == 3 && done[0].range().end() == 7, "the comment is on the word");
  const auto& open = document.texts(1).text().base().comments();
  require(open.size() == 1 && open[0].range().start() == 0 && open[0].range().end() == 1,
          "the comment is on the mark");
  const std::string markdown = grparse::render_markdown(document);
  for (const char* line : {"- [x] done\n", "- [ ] open\n", "- [x] I agree\n", "- [x] **bold**\n", "- [x] **wide**\n", "- [x] ☐ odd"}) {
    require(markdown.contains(line), std::string("the Markdown has ") + line + " in " + markdown);
  }
  require(grparse::render_html(document).contains("<p>☒  done</p>"), "the HTML shows the state");
}

void verify_runs_of_a_cell() {
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  table->set_rows(1);
  table->set_columns(2);
  officev1::TableCellData* cell = table->add_cells();
  cell->set_name("A1");
  cell->set_text("né 1\nlink");
  add_run("né", 2, cell->add_paragraphs())->set_weight(150);
  add_run(" 1", 2, cell->mutable_paragraphs(0));
  add_run("link", 4, cell->add_paragraphs())->set_hyperlink_url("https://example.com/a");
  // A table in the cell is in its text and not in its paragraphs.
  officev1::TableCellData* other = table->add_cells();
  other->set_name("B1");
  other->set_column(1);
  other->set_text("before\ninner");
  add_run("before", 6, other->add_paragraphs())->set_italic(true);
  grparse::DoclingMapper mapper;
  mapper.consume(event);
  const docv1::Document document = finish(&mapper);
  const docv1::TableData& data = document.tables(0).data();
  for (const docv1::TableCell* one : {&data.table_cells(0), &data.grid(0).cells(0)}) {
    require_equal(one->text(), std::string("né 1\nlink"), "the text stays");
    require_equal(one->spans_size(), 2, "the bold word and the link");
    require(one->spans(0).formatting().bold() && one->spans(0).range().start() == 0 && one->spans(0).range().end() == 2,
            "the word is bold");
    require(one->spans(1).hyperlink() == "https://example.com/a" && one->spans(1).range().start() == 5 &&
                one->spans(1).range().end() == 9,
            "the link is on its word");
  }
  require_equal(data.table_cells(1).spans_size(), 0, "no span where the runs are not the whole text");
}

void verify_numbers_of_headings() {
  grparse::DoclingMapper mapper;
  long long offset = 0;
  const auto heading = [&](const std::string& label, bool numbered, const std::vector<std::pair<std::string, long long>>& runs) {
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_outline_level(2);
    paragraph->set_list_level(label.empty() ? -1 : 1);
    paragraph->set_list_label(label);
    paragraph->set_list_numbered(numbered);
    paragraph->set_char_offset(offset);
    long long in_line = 0;
    for (const auto& [text, length] : runs) {
      add_run(text, length, paragraph)->set_char_offset(offset);
      officev1::LineBox* line = paragraph->add_line_rects();
      line->set_char_start(static_cast<int>(in_line));
      line->set_char_end(static_cast<int>(in_line + length));
      line->set_width_twips(100);
      line->set_height_twips(20);
      offset += length;
      in_line += length;
    }
    if (runs.size() > 1) paragraph->mutable_runs(1)->set_hyperlink_url("https://example.com/a");
    ++offset;
    mapper.consume(event);
  };
  heading("第1.1", true, {{"Scope ", 6}, {"né", 2}});
  heading("•", false, {{"Bullet", 6}});
  heading("", false, {{"Plain", 5}});
  heading("1.2", true, {{" ", 1}});
  officev1::StreamPagesResponse linked_event;
  officev1::Paragraph* starts_with_link = linked_event.mutable_paragraph();
  starts_with_link->set_outline_level(2);
  starts_with_link->set_list_level(1);
  starts_with_link->set_list_label("1.3");
  starts_with_link->set_list_numbered(true);
  starts_with_link->set_char_offset(-1);
  officev1::TextRun* link = add_run("Link", 4, starts_with_link);
  link->set_hyperlink_url("https://example.com/b");
  link->set_weight(150);
  add_run("Plain", 5, starts_with_link)->set_weight(100);
  mapper.consume(linked_event);
  officev1::StreamPagesResponse event;
  officev1::Comment* comment = event.mutable_comment();
  comment->set_text("note");
  comment->set_char_start(6);
  comment->set_char_end(8);
  mapper.consume(event);
  const docv1::Document document = finish(&mapper);
  const docv1::TextItemBase& scope = document.texts(0).section_header().base();
  require_equal(scope.text(), std::string("第1.1 Scope né"), "the heading has its number");
  require_equal(scope.spans_size(), 1, "the link");
  require(scope.spans(0).range().start() == 11 && scope.spans(0).range().end() == 13, "the link is on its word");
  require(scope.comments_size() == 1 && scope.comments(0).range().start() == 11 && scope.comments(0).range().end() == 13,
          "the comment is on its word");
  require(scope.prov_size() == 2 && scope.prov(0).charspan().start() == 0 && scope.prov(0).charspan().end() == 11 &&
              scope.prov(1).charspan().start() == 11 && scope.prov(1).charspan().end() == 13,
          "the first line has the number");
  const auto found = std::ranges::find_if(document.texts(), [](const docv1::BaseTextItem& text) {
    return text.section_header().base().text().ends_with("LinkPlain");
  });
  require(found != document.texts().end(), "the heading is there");
  const docv1::BaseTextItem& linked = *found;
  require_equal(linked.section_header().base().text(), std::string("1.3 LinkPlain"), "the heading that starts with a link");
  require(linked.section_header().base().spans_size() == 1 && linked.section_header().base().spans(0).range().start() == 4 &&
              linked.section_header().base().spans(0).range().end() == 8 && linked.section_header().base().spans(0).formatting().bold(),
          "its number looks like the text and not like the link");
  require_equal(document.texts(1).section_header().base().text(), std::string("Bullet"), "a bullet is no number");
  require_equal(document.texts(2).section_header().base().text(), std::string("Plain"), "no number, no change");
  for (const docv1::BaseTextItem& text : document.texts()) {
    require(!text.has_section_header() || !text.section_header().base().text().starts_with("1.2"), "no heading of a number alone");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_text_runs_test", "ok", {verify_checkbox_lines, verify_runs_of_a_cell, verify_numbers_of_headings});
}
