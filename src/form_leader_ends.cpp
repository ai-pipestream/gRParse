#include "form_leader_ends.h"

#include <algorithm>
#include <string>
#include <vector>

#include "document_tree_edit.h"
#include "form_area_lines.h"
#include "grparse/document_assembly.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

// The dots a text ends in, spaces between them aside.
int dots_at_end(const std::string& text) {
  int dots = 0;
  for (auto at = text.rbegin(); at != text.rend() && (*at == '.' || *at == ' '); ++at) {
    if (*at == '.') ++dots;
  }
  return dots;
}

bool lettered(const std::string& text) {
  return std::ranges::any_of(text, [](char c) { return c != '.' && c != ' '; });
}

// Two lines are set on one printed row.
bool one_row(const PrintedLine& a, const PrintedLine& b) {
  const double shared = std::min(a.box.b, b.box.b) - std::max(a.box.t, b.box.t);
  return shared > 0.5 * std::min(a.box.height(), b.box.height());
}

// A field stands on the line of `end`, after it and within reach.
bool leads_to_a_field(const PrintedLine& end, std::span<const fk::Box> fields) {
  const double height = end.box.height();
  return std::ranges::any_of(fields, [&](const fk::Box& field) {
    const double shared = std::min(end.box.b, field.b) - std::max(end.box.t, field.t);
    return shared > 0.5 * std::min(height, field.height()) && field.l > end.box.r - 1 &&
           field.l - end.box.r <= kLeaderReach * height;
  });
}

// The line of `lines` after which the block is cut: the first that ends its
// printed row, and with the lines of that row before it a lettered text,
// in a leader that leads to a field, with a line under it. -1 when none.
int cut_after(const std::vector<PrintedLine>& lines, std::span<const fk::Box> fields) {
  int dots = 0;
  bool text = false;
  for (size_t at = 0; at + 1 < lines.size(); ++at) {
    const PrintedLine& line = lines[at];
    if (at > 0 && !one_row(lines[at - 1], line)) {
      dots = 0;
      text = false;
    }
    if (lettered(line.text)) {
      text = true;
      dots = dots_at_end(line.text);
    } else {
      dots += dots_at_end(line.text);
    }
    if (one_row(line, lines[at + 1])) continue;
    if (text && dots >= 2 && leads_to_a_field(line, fields)) return static_cast<int>(at);
  }
  return -1;
}

bool plain(const docv1::BaseTextItem& item, int page) {
  if (item.item_case() != docv1::BaseTextItem::kText || !is_block(item, page)) return false;
  const docv1::TextItemBase& base = item.text().base();
  return base.label() != docv1::DOC_ITEM_LABEL_SECTION_HEADER && base.children().empty() &&
         (base.orig().empty() || base.orig() == base.text());
}

// Gives the two parts of `whole` its formatting runs, each cut to its
// part. Runs count code points of the whole text; they are kept only when
// that text is the two parts' texts with one space between.
void part_runs(const docv1::TextItemBase& whole, docv1::TextItemBase* head,
               docv1::TextItemBase* rest) {
  if (head->text() + " " + rest->text() != whole.text()) return;
  const int32_t cut = static_cast<int32_t>(utf8_codepoint_count(head->text()));
  for (const docv1::InlineSpan& run : whole.spans()) {
    if (run.range().start() < cut) {
      docv1::InlineSpan* kept = head->add_spans();
      *kept = run;
      kept->mutable_range()->set_end(std::min(run.range().end(), cut));
    }
    if (run.range().end() > cut + 1) {
      docv1::InlineSpan* moved = rest->add_spans();
      *moved = run;
      moved->mutable_range()->set_start(std::max(run.range().start(), cut + 1) - cut - 1);
      moved->mutable_range()->set_end(run.range().end() - cut - 1);
    }
  }
}

}  // namespace

void cut_leader_ends(docv1::Document* document, int page, const PageSpace& space,
                     const PageWords& words, std::span<const fk::Box> fields) {
  // Items added here come after the ones that were there and are looked at
  // in their turn.
  for (int index = 0; index < document->texts_size(); ++index) {
    if (!plain(document->texts(index), page)) continue;
    const docv1::TextItemBase whole = document->texts(index).text().base();
    const std::vector<PrintedLine> lines =
        printed_lines(whole.prov(), whole.orig(), whole.text(), page, space, words);
    const int cut = cut_after(lines, fields);
    if (cut < 0) continue;
    std::vector<const PrintedLine*> head;
    std::vector<const PrintedLine*> rest;
    for (size_t at = 0; at < lines.size(); ++at) {
      (static_cast<int>(at) <= cut ? head : rest).push_back(&lines[at]);
    }
    const std::string ref = "#/texts/" + std::to_string(document->texts_size());
    docv1::TextItemBase* base = document->add_texts()->mutable_text()->mutable_base();
    *base = whole;
    base->set_self_ref(ref);
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->clear_label_raw();
    keep_lines(rest, whole, base);
    docv1::TextItemBase* kept = document->mutable_texts(index)->mutable_text()->mutable_base();
    keep_lines(head, whole, kept);
    part_runs(whole, kept, base);
    auto* siblings = children_of(document, whole.parent().ref());
    if (siblings == nullptr) continue;
    google::protobuf::RepeatedPtrField<docv1::RefItem> children;
    for (const docv1::RefItem& child : *siblings) {
      *children.Add() = child;
      if (child.ref() == whole.self_ref()) children.Add()->set_ref(ref);
    }
    siblings->Swap(&children);
  }
}

}  // namespace grparse::pdf_form
