#include "form_area_lines.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <utility>
#include <vector>

#include "document_tree_edit.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;

bool on_this_page_only(const docv1::TextItemBase& base, int page) {
  return !base.prov().empty() && std::ranges::all_of(base.prov(), [page](const auto& entry) {
    return entry.page_no() == page;
  });
}

bool is_area(const docv1::BaseTextItem& item, int page) {
  if (item.item_case() != docv1::BaseTextItem::kText) return false;
  const docv1::TextItemBase& base = item.text().base();
  const bool area = base.label() == docv1::DOC_ITEM_LABEL_FORM ||
                    base.label() == docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION ||
                    base.label() == docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX;
  return area && base.children().empty() && on_this_page_only(base, page) &&
         !base.parent().ref().starts_with("#/field_items/");
}

}  // namespace

bool is_block(const docv1::BaseTextItem& item, int page) {
  if (item.item_case() != docv1::BaseTextItem::kText &&
      item.item_case() != docv1::BaseTextItem::kListItem &&
      item.item_case() != docv1::BaseTextItem::kSectionHeader) {
    return false;
  }
  const docv1::TextItemBase* base = text_base_of(item);
  if (base == nullptr || !on_this_page_only(*base, page)) return false;
  switch (base->label()) {
    case docv1::DOC_ITEM_LABEL_TEXT:
    case docv1::DOC_ITEM_LABEL_PARAGRAPH:
    case docv1::DOC_ITEM_LABEL_LIST_ITEM:
    case docv1::DOC_ITEM_LABEL_SECTION_HEADER:
    case docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED:
    case docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED:
      return !base->parent().ref().starts_with("#/field_items/");
    default:
      return false;
  }
}

namespace {

// The end of a line of the page's words that a block's text reaches.
struct Reach {
  int item = 0;
  int word = 0;
};

int32_t code_points(const std::string& text) {
  return static_cast<int32_t>(utf8_codepoint_count(text));
}

// The line's pieces as provenance entries of `base`, their spans moved by
// `shift`, appended in order.
void add_pieces(const PrintedLine& line, const docv1::TextItemBase& from, int32_t shift,
                google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov) {
  for (size_t at = 0; at < line.pieces.size(); ++at) {
    docv1::ProvenanceItem* entry = prov->Add();
    *entry = from.prov(line.pieces[at]);
    if (at < line.spans.size()) {
      entry->mutable_charspan()->set_start(shift + line.spans[at].first);
      entry->mutable_charspan()->set_end(shift + line.spans[at].second);
    }
  }
}

// Spans of provenance count the printed text when the item keeps one.
const std::string& printed(const docv1::TextItemBase& base) {
  return base.orig().empty() ? base.text() : base.orig();
}

}  // namespace

void keep_lines(std::span<const PrintedLine* const> lines, const docv1::TextItemBase& from,
                docv1::TextItemBase* base) {
  base->set_text(lines.front()->text);
  base->set_orig(lines.front()->text);
  // Formatting runs counted positions in the text that was.
  base->clear_spans();
  base->clear_prov();
  add_pieces(*lines.front(), from, 0, base->mutable_prov());
  for (const PrintedLine* line : lines.subspan(1)) append_line(*line, from, base);
}

void append_line(const PrintedLine& line, const docv1::TextItemBase& from,
                 docv1::TextItemBase* base) {
  const int32_t shift = code_points(printed(*base)) + 1;
  if (!base->orig().empty()) base->set_orig(base->orig() + " " + line.text);
  base->set_text(base->text() + " " + line.text);
  add_pieces(line, from, shift, base->mutable_prov());
}

namespace {

// The item as one of its lines, a plain text.
void become_line(const PrintedLine& line, const docv1::TextItemBase& whole,
                 docv1::TextItemBase* base) {
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->clear_label_raw();
  const PrintedLine* const one[] = {&line};
  keep_lines(one, whole, base);
}

void prepend_line(const PrintedLine& line, const docv1::TextItemBase& from,
                  docv1::TextItemBase* base) {
  const int32_t shift = code_points(line.text) + 1;
  if (!base->orig().empty()) base->set_orig(line.text + " " + base->orig());
  base->set_text(line.text + " " + base->text());
  google::protobuf::RepeatedPtrField<docv1::ProvenanceItem> prov;
  add_pieces(line, from, 0, &prov);
  for (docv1::ProvenanceItem& entry : *base->mutable_prov()) {
    if (entry.has_charspan()) {
      entry.mutable_charspan()->set_start(entry.charspan().start() + shift);
      entry.mutable_charspan()->set_end(entry.charspan().end() + shift);
    }
    *prov.Add() = std::move(entry);
  }
  base->mutable_prov()->Swap(&prov);
}

// Whether `next` is `line` gone on: a label wrapped at the end of the
// measure. `line` ends in a word (a letter, a comma or a hyphen: not a
// leader's dot, a line number or the end of a sentence), `next` is the line
// set directly under it in the same size, starting at or after its start
// and before its middle, and the first word of `next` would not have fitted
// after `line` within `right`, the right edge of the area's text.
bool wraps(const PrintedLine& line, const PrintedLine& next,
           const docv1::TextItemBase& whole, const PageSpace& space, double right) {
  if (line.text.empty() || next.pieces.empty()) return false;
  const unsigned char last = static_cast<unsigned char>(line.text.back());
  if (!(std::isalpha(last) != 0 || last == ',' || last == '-' || last >= 0x80)) return false;
  const double height = line.box.height();
  if (std::min(height, next.box.height()) < 0.8 * std::max(height, next.box.height())) {
    return false;
  }
  if (next.box.t < line.box.t + 0.5 * height || next.box.t > line.box.b + height) return false;
  if (next.box.l < line.box.l - 0.5 * height || next.box.l > (line.box.l + line.box.r) / 2) {
    return false;
  }
  const form_keying::Box word = keying_box(whole.prov(next.pieces.front()).bbox(), space);
  const double advance = line.box.width() / std::max(1, code_points(line.text));
  return line.box.r + advance + word.width() > right;
}

}  // namespace

void split_form_areas(docv1::Document* document, int page, const PageSpace& space,
                      const PageWords& words, std::set<std::string>* emptied) {
  // Where each block's last line stops and its first line starts, by line
  // of the page's words.
  std::map<int, Reach> stops;
  std::map<int, Reach> starts;
  const int count = document->texts_size();
  for (int index = 0; index < count; ++index) {
    if (!is_block(document->texts(index), page)) continue;
    const docv1::TextItemBase& base = *text_base_of(document->texts(index));
    const std::vector<PrintedLine> lines =
        printed_lines(base.prov(), base.orig(), base.text(), page, space, words);
    if (lines.empty()) continue;
    if (const PrintedLine& last = lines.back(); last.page_line >= 0) {
      const auto [found, first] = stops.try_emplace(last.page_line, Reach{index, last.last_word});
      if (!first && last.last_word > found->second.word) found->second = {index, last.last_word};
    }
    // A text that leads into a block changes what its spans count from:
    // only a plain paragraph or check box label, without marker or
    // formatting runs, takes one.
    const bool plain = document->texts(index).item_case() == docv1::BaseTextItem::kText &&
                       base.spans().empty() && base.orig() == base.text();
    if (const PrintedLine& head = lines.front(); plain && head.page_line >= 0) {
      const auto [found, first] =
          starts.try_emplace(head.page_line, Reach{index, head.first_word});
      if (!first && head.first_word < found->second.word) found->second = {index, head.first_word};
    }
  }

  for (int index = 0; index < count; ++index) {
    if (!is_area(document->texts(index), page)) continue;
    const docv1::TextItemBase whole = document->texts(index).text().base();
    std::vector<PrintedLine> lines =
        printed_lines(whole.prov(), whole.orig(), whole.text(), page, space, words);
    if (lines.empty()) continue;
    double right = lines.front().box.r;
    for (const PrintedLine& line : lines) right = std::max(right, line.box.r);
    // The lines that stay the area's own, and for each whether it goes on
    // the line before it in the list.
    std::vector<const PrintedLine*> own;
    std::vector<bool> goes_on;
    const PrintedLine* before = nullptr;
    for (const PrintedLine& line : lines) {
      const auto stop = stops.find(line.page_line);
      const auto start = starts.find(line.page_line);
      if (line.page_line >= 0 && stop != stops.end() && line.first_word > stop->second.word) {
        append_line(line, whole, mutable_text_base_of(document->mutable_texts(stop->second.item)));
        stop->second.word = line.last_word;
      } else if (line.page_line >= 0 && start != starts.end() &&
                 line.last_word < start->second.word) {
        prepend_line(line, whole,
                     mutable_text_base_of(document->mutable_texts(start->second.item)));
        start->second.word = line.first_word;
      } else {
        goes_on.push_back(before != nullptr && !own.empty() && own.back() == before &&
                          wraps(*before, line, whole, space, right));
        own.push_back(&line);
      }
      before = &line;
    }
    const std::string first = "#/texts/" + std::to_string(index);
    if (own.empty()) {
      docv1::TextItemBase* base = document->mutable_texts(index)->mutable_text()->mutable_base();
      base->clear_text();
      base->clear_orig();
      base->clear_prov();
      base->clear_spans();
      emptied->insert(first);
      continue;
    }
    std::vector<std::string> added;
    become_line(*own.front(), whole,
                document->mutable_texts(index)->mutable_text()->mutable_base());
    int last = index;
    for (size_t line = 1; line < own.size(); ++line) {
      if (goes_on[line]) {
        append_line(*own[line], whole, mutable_text_base_of(document->mutable_texts(last)));
        continue;
      }
      last = document->texts_size();
      std::string ref = "#/texts/" + std::to_string(last);
      docv1::TextItemBase* base = document->add_texts()->mutable_text()->mutable_base();
      *base = whole;
      base->set_self_ref(ref);
      become_line(*own[line], whole, base);
      added.push_back(std::move(ref));
    }
    if (auto* siblings = children_of(document, whole.parent().ref()); siblings != nullptr) {
      google::protobuf::RepeatedPtrField<docv1::RefItem> children;
      for (const docv1::RefItem& child : *siblings) {
        *children.Add() = child;
        if (child.ref() != first) continue;
        for (const std::string& ref : added) children.Add()->set_ref(ref);
      }
      siblings->Swap(&children);
    }
  }
}

}  // namespace grparse::pdf_form
