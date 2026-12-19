#include "form_line_ends.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "document_tree_edit.h"
#include "form_area_lines.h"
#include "form_keying/geometry.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

// A field counts as right over or under a part of a line up to this far
// from it, and from this far into it (points).
constexpr double kNear = 14.0;
constexpr double kInto = 3.0;
// A field stands on a line when it shares this much of the lower of the two
// heights with it.
constexpr double kOnLine = 0.3;

bool check_box_label(const docv1::TextItemBase& base) {
  return base.label() == docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED ||
         base.label() == docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED;
}

int32_t code_points(const std::string& text) {
  return static_cast<int32_t>(utf8_codepoint_count(text));
}

// A field stands between two parts of a line.
bool parted(const fk::Box& left, const fk::Box& right, std::span<const fk::Box> fields) {
  const double top = std::min(left.t, right.t);
  const double bottom = std::max(left.b, right.b);
  return std::ranges::any_of(fields, [&](const fk::Box& field) {
    const double shared = std::min(bottom, field.b) - std::max(top, field.t);
    const double middle = (field.l + field.r) / 2;
    return shared > kOnLine * std::min(bottom - top, field.height()) && middle > left.r - 1 &&
           middle < right.l + 1;
  });
}

// The field a part of a line stands over (`below`) or under, by the widest
// stretch they share; -1 when none is near.
int served(const fk::Box& part, bool below, std::span<const fk::Box> fields) {
  int best = -1;
  double widest = 0.0;
  for (size_t at = 0; at < fields.size(); ++at) {
    const fk::Box& field = fields[at];
    const double gap = below ? field.t - part.b : part.t - field.b;
    if (gap < -kInto || gap > kNear) continue;
    const double shared = std::min(part.r, field.r) - std::max(part.l, field.l);
    if (shared > widest) {
      widest = shared;
      best = static_cast<int>(at);
    }
  }
  return best;
}

// Two parts of a line belong to different fields.
bool of_other_fields(const fk::Box& left, const fk::Box& right,
                     std::span<const fk::Box> fields) {
  for (const bool below : {true, false}) {
    if (served(left, below, fields) != served(right, below, fields)) return true;
  }
  return std::ranges::any_of(fields, [&](const fk::Box& field) {
    return (fk::intersection_area(left, field) > 0) != (fk::intersection_area(right, field) > 0);
  });
}

// Where a block's last line stops. Nothing joins a check box label, which
// names its own box; one on the line still parts what comes after it from
// what came before.
struct End {
  int item = 0;
  int word = 0;
  fk::Box box;
  bool label = false;
};

// A block that is one line.
struct Tail {
  int item = 0;
  PrintedLine line;
};

void clear(docv1::TextItemBase* base) {
  base->clear_text();
  base->clear_orig();
  base->clear_prov();
  base->clear_spans();
}

// Adds `tail`'s line and formatting runs to the end of `onto`.
void append(const Tail& tail, const docv1::TextItemBase& from, docv1::TextItemBase* onto) {
  // Runs count the text; a marker the tail keeps apart is printed before it.
  const std::string& printed = from.orig().empty() ? from.text() : from.orig();
  const bool counted = tail.line.text == printed && printed.ends_with(from.text());
  const int32_t start =
      code_points(onto->text()) + 1 + code_points(printed) - code_points(from.text());
  append_line(tail.line, from, onto);
  if (!counted) return;
  for (docv1::InlineSpan run : from.spans()) {
    run.mutable_range()->set_start(run.range().start() + start);
    run.mutable_range()->set_end(run.range().end() + start);
    *onto->add_spans() = std::move(run);
  }
}

}  // namespace

void join_line_ends(docv1::Document* document, const PageItems& items, const PageSpace& space,
                    const PageWords& words, std::span<const fk::Box> fields,
                    std::set<std::string>* emptied) {
  const int page = items.page();
  std::map<int, std::vector<End>> ends;
  std::vector<Tail> tails;
  for (const int index : items.texts(*document)) {
    if (!is_block(document->texts(index), page)) continue;
    const docv1::TextItemBase& base = *text_base_of(document->texts(index));
    if (base.text().empty()) continue;
    std::vector<PrintedLine> lines =
        printed_lines(base.prov(), base.orig(), base.text(), page, space, words);
    if (lines.empty() || lines.back().page_line < 0) continue;
    const bool label = check_box_label(base);
    const bool placed = std::ranges::all_of(lines, [](const PrintedLine& line) {
      return line.spans.size() == line.pieces.size();
    });
    if (!placed && !label) continue;
    ends[lines.back().page_line].push_back(
        {index, lines.back().last_word, lines.back().box, label});
    // A heading stays a heading, whichever kind of item carries it.
    const bool plain = document->texts(index).item_case() != docv1::BaseTextItem::kSectionHeader &&
                       base.label() != docv1::DOC_ITEM_LABEL_SECTION_HEADER && !label;
    if (plain && placed && base.children().empty() && lines.size() == 1) {
      tails.push_back({index, std::move(lines.front())});
    }
  }
  std::ranges::sort(tails, {}, [](const Tail& tail) {
    return std::pair(tail.line.page_line, tail.line.first_word);
  });
  for (const Tail& tail : tails) {
    std::vector<End>& on_line = ends[tail.line.page_line];
    End* head = nullptr;
    for (End& end : on_line) {
      if (end.item != tail.item && end.word < tail.line.first_word &&
          (head == nullptr || end.word > head->word)) {
        head = &end;
      }
    }
    if (head == nullptr || head->label || parted(head->box, tail.line.box, fields) ||
        of_other_fields(head->box, tail.line.box, fields)) {
      continue;
    }
    const docv1::TextItemBase from = *text_base_of(document->texts(tail.item));
    append(tail, from, mutable_text_base_of(document->mutable_texts(head->item)));
    clear(mutable_text_base_of(document->mutable_texts(tail.item)));
    emptied->insert("#/texts/" + std::to_string(tail.item));
    // The head's line now stops where the tail did, and the tail ends none.
    head->word = tail.line.last_word;
    head->box = fk::enclosing(std::vector<fk::Box>{head->box, tail.line.box});
    std::erase_if(on_line, [&](const End& end) { return end.item == tail.item; });
  }
}

}  // namespace grparse::pdf_form
