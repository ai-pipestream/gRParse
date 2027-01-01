// A paragraph with formulas in its lines: the text and the formulas, in the
// order they stand, in one inline group.

#include "grparse/office_fold/writer_fold.h"

#include <algorithm>
#include <string>
#include <vector>

#include "grparse/office_fold/run_text.h"
#include "grparse/office_fold/value_convert.h"

namespace grparse::office_fold {

namespace {

// The lines a piece of a paragraph is on, counted from the piece's start.
// `from` and `to` are the piece's characters in the paragraph.
google::protobuf::RepeatedPtrField<officev1::LineBox> lines_of_piece(
    const officev1::Paragraph& paragraph, long long from, long long to) {
  google::protobuf::RepeatedPtrField<officev1::LineBox> lines;
  for (const officev1::LineBox& line : paragraph.line_rects()) {
    const bool measured = line.char_start() >= 0 && line.char_end() > line.char_start();
    if (!measured) {
      *lines.Add() = line;
      continue;
    }
    const long long start = std::max<long long>(line.char_start(), from);
    const long long end = std::min<long long>(line.char_end(), to);
    if (end <= start) continue;
    officev1::LineBox* piece = lines.Add();
    *piece = line;
    piece->set_char_start(clamp32(start - from));
    piece->set_char_end(clamp32(end - from));
  }
  return lines;
}

}  // namespace

bool WriterFold::has_formulas_in_line(const officev1::Paragraph& paragraph) {
  // A heading keeps its text whole and its formulas beside it, and so does
  // a line that is a checkbox's.
  if (paragraph.style() == "Title" || paragraph.outline_level() >= 1) return false;
  if (starting_checkbox(paragraph.runs()).has_value()) return false;
  return std::ranges::any_of(paragraph.runs(), [&](const officev1::TextRun& run) {
    return marks_object(run) && !arena_.loose_formula(run.anchored_object()).empty();
  });
}

void WriterFold::fold_with_formulas(const officev1::Paragraph& paragraph) {
  // A list item holds the group. Other text is the group.
  std::string host = "#/body";
  if (paragraph.list_level() >= 0) {
    TextHandle item = add_paragraph_item(paragraph, std::nullopt);
    if (!paragraph.style().empty()) item.base->set_style_name(paragraph.style());
    arena_.add_caret_prov(item.base->mutable_prov(), paragraph.page_index(),
                          paragraph.start(), paragraph.end(), 0, 0);
    host = item.ref;
  }
  const std::string group = arena_.add_group(host, docv1::GROUP_LABEL_INLINE, "group",
                                             docv1::CONTENT_LAYER_BODY)->self_ref();
  const std::string& place = host == "#/body" ? group : host;
  arena_.report_gap_of(paragraph, "paragraph", paragraph.page_index(), place);
  paragraph_starts_[{paragraph.page_index(), paragraph.start().x(), paragraph.start().y()}] = place;

  // Where the piece being gathered starts in the paragraph, and its runs.
  long long from = 0;
  TextRuns piece;
  const auto close_piece = [&] {
    const long long length = runs_length(piece);
    if (!concat_runs(piece).empty()) {
      TextHandle text = arena_.add_text(TextKind::kText, docv1::DOC_ITEM_LABEL_TEXT,
                                        docv1::CONTENT_LAYER_BODY, group);
      fill_from_runs(piece, text);
      if (!paragraph.style().empty()) text.base->set_style_name(paragraph.style());
      if (paragraph.char_offset() >= 0) {
        anchors_.add_body_span(paragraph.char_offset() + from,
                               paragraph.char_offset() + from + length, text.ref);
      }
      const auto lines = lines_of_piece(paragraph, from, from + length);
      if (!lines.empty()) {
        arena_.add_line_prov(text.base->mutable_prov(), lines, 0, length);
      } else {
        arena_.add_caret_prov(text.base->mutable_prov(), paragraph.page_index(),
                              paragraph.start(), paragraph.end(), 0, length);
      }
    }
    from += length;
    piece.Clear();
  };
  for (const officev1::TextRun& run : paragraph.runs()) {
    const std::string formula =
        marks_object(run) ? arena_.loose_formula(run.anchored_object()) : std::string();
    if (formula.empty()) {
      *piece.Add() = run;
      continue;
    }
    close_piece();
    arena_.place_formula(formula, group);
  }
  close_piece();
}

}  // namespace grparse::office_fold
