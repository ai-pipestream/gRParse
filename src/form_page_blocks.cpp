#include "form_page_blocks.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "document_tree_edit.h"
#include "form_keying/blocks.h"
#include "form_keying/geometry.h"
#include "form_keying_checkbox_blocks.h"
#include "form_keying_page.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

constexpr std::string_view kTexts = "#/texts/";

enum class Part { kFixed, kBlock, kArea };

bool area_label(docv1::DocItemLabel label) {
  return label == docv1::DOC_ITEM_LABEL_FORM || label == docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION ||
         label == docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX;
}

// What an item is to the page: a block that text can move in and out of, a
// form area to take apart, or neither.
Part part_of(const docv1::BaseTextItem& item, int page) {
  const auto kind = item.item_case();
  if (kind != docv1::BaseTextItem::kText && kind != docv1::BaseTextItem::kListItem &&
      kind != docv1::BaseTextItem::kSectionHeader && kind != docv1::BaseTextItem::kTitle) {
    return Part::kFixed;
  }
  const docv1::TextItemBase* base = text_base_of(item);
  if (base == nullptr || base->prov().empty() || !base->children().empty() ||
      base->parent().ref().starts_with("#/field_items/") ||
      !std::ranges::all_of(base->prov(),
                           [page](const auto& entry) { return entry.page_no() == page; })) {
    return Part::kFixed;
  }
  if (area_label(base->label())) {
    return kind == docv1::BaseTextItem::kText ? Part::kArea : Part::kFixed;
  }
  return keying_label(base->label()) == fk::Label::kOther ? Part::kFixed : Part::kBlock;
}

// One item's words on one printed line.
struct Run {
  int item = 0;
  PrintedLine line;
};

int32_t code_points(const std::string& text) {
  return static_cast<int32_t>(utf8_codepoint_count(text));
}

// The run's pieces as provenance entries, their spans moved by `shift`.
void add_pieces(const Run& run, const docv1::TextItemBase& from, int32_t shift,
                google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov) {
  for (size_t at = 0; at < run.line.pieces.size(); ++at) {
    docv1::ProvenanceItem* entry = prov->Add();
    *entry = from.prov(run.line.pieces[at]);
    entry->mutable_charspan()->set_start(shift + run.line.spans[at].first);
    entry->mutable_charspan()->set_end(shift + run.line.spans[at].second);
  }
}

// The page being settled: its runs, and the items as they were.
struct Page {
  std::vector<Run> runs;
  std::map<int, std::vector<int>> runs_of;
  std::map<int, docv1::TextItemBase> before;

  const docv1::TextItemBase& source(int run) const {
    return before.at(runs[static_cast<size_t>(run)].item);
  }
};

// Gives `base` the text of `block`, runs of the page in the block's order.
void rewrite(const Page& page, int item, const std::vector<int>& block,
             docv1::TextItemBase* base) {
  const std::vector<int>& own = page.runs_of.at(item);
  const docv1::TextItemBase& was = page.before.at(item);
  if (block.size() > own.size() && std::equal(own.begin(), own.end(), block.begin())) {
    // Lines after the item's last: the text goes on.
    std::string printed = was.orig().empty() ? was.text() : was.orig();
    std::string text = was.text();
    for (size_t at = own.size(); at < block.size(); ++at) {
      const Run& run = page.runs[static_cast<size_t>(block[at])];
      add_pieces(run, page.source(block[at]), code_points(printed) + 1, base->mutable_prov());
      printed += " " + run.line.text;
      text += " " + run.line.text;
    }
    base->set_text(text);
    if (!was.orig().empty()) base->set_orig(printed);
    return;
  }
  base->clear_prov();
  // Formatting runs counted positions in the text that was.
  base->clear_spans();
  std::string printed;
  for (const int at : block) {
    const Run& run = page.runs[static_cast<size_t>(at)];
    add_pieces(run, page.source(at), printed.empty() ? 0 : code_points(printed) + 1,
               base->mutable_prov());
    printed += (printed.empty() ? "" : " ") + run.line.text;
  }
  // The marker printed before the text, when the item keeps one apart.
  const std::string marker =
      was.orig().size() > was.text().size() && was.orig().ends_with(was.text())
          ? was.orig().substr(0, was.orig().size() - was.text().size())
          : std::string();
  base->set_text(!marker.empty() && printed.starts_with(marker) ? printed.substr(marker.size())
                                                                : printed);
  base->set_orig(printed);
}

// Where a new item made of a line of `source` goes: the list it joins, and
// the member it follows. A list holds list items only, so a line that left
// one follows its list.
std::pair<std::string, std::string> place_after(docv1::Document* document, int source) {
  const std::string ref = std::string(kTexts) + std::to_string(source);
  const docv1::BaseTextItem& item = document->texts(source);
  const std::string parent = text_base_of(item)->parent().ref();
  if (item.item_case() == docv1::BaseTextItem::kListItem && parent.starts_with("#/groups/")) {
    if (const docv1::RefItem* above = parent_of(document, parent)) return {above->ref(), parent};
  }
  return {parent, ref};
}

}  // namespace

void settle_page_blocks(docv1::Document* document, int page_number, const PageSpace& space,
                        const PageWords& words, std::span<const fk::Widget> widgets,
                        std::set<std::string>* emptied) {
  Page page;
  std::set<int> areas;
  const int count = document->texts_size();
  for (int index = 0; index < count; ++index) {
    const Part part = part_of(document->texts(index), page_number);
    if (part == Part::kFixed) continue;
    const docv1::TextItemBase& base = *text_base_of(document->texts(index));
    std::vector<PrintedLine> lines =
        printed_lines(base.prov(), base.orig(), base.text(), page_number, space, words);
    const bool placed = !lines.empty() && std::ranges::all_of(lines, [](const PrintedLine& line) {
      return line.spans.size() == line.pieces.size();
    });
    if (!placed) continue;
    if (part == Part::kArea) areas.insert(index);
    page.before.emplace(index, base);
    for (PrintedLine& line : lines) {
      page.runs_of[index].push_back(static_cast<int>(page.runs.size()));
      page.runs.push_back({index, std::move(line)});
    }
  }
  if (page.runs.empty()) return;

  // The page's lines: the runs on one line of its words, in their order;
  // a run the page has no words for is a line by itself.
  std::map<int, std::vector<int>> on_line;
  std::vector<std::vector<int>> lines;
  for (size_t run = 0; run < page.runs.size(); ++run) {
    const int line = page.runs[run].line.page_line;
    if (line >= 0) on_line[line].push_back(static_cast<int>(run));
  }
  for (auto& [line, runs] : on_line) {
    std::ranges::stable_sort(runs, {}, [&](int run) {
      return page.runs[static_cast<size_t>(run)].line.first_word;
    });
    lines.push_back(std::move(runs));
  }
  for (size_t run = 0; run < page.runs.size(); ++run) {
    if (page.runs[run].line.page_line < 0) lines.push_back({static_cast<int>(run)});
  }
  std::vector<fk::TextCell> cells;
  for (size_t line = 0; line < lines.size(); ++line) {
    fk::TextCell cell;
    cell.index = static_cast<int>(line);
    std::vector<fk::Box> boxes;
    for (const int run : lines[line]) {
      const PrintedLine& printed = page.runs[static_cast<size_t>(run)].line;
      cell.text += (cell.text.empty() ? "" : " ") + printed.text;
      boxes.push_back(printed.box);
    }
    cell.box = fk::enclosing(boxes);
    cells.push_back(std::move(cell));
  }

  // The blocks as the document has them, each around its own lines. An item
  // that goes on at the top of the next column is a block in each: one box
  // around both would take in what stands between them.
  std::vector<fk::Region> held;
  std::vector<int> item_of;
  for (const auto& [item, runs] : page.runs_of) {
    if (areas.contains(item)) continue;
    const fk::Box* above = nullptr;
    std::vector<fk::Box> boxes;
    for (const int run : runs) {
      const PrintedLine& printed = page.runs[static_cast<size_t>(run)].line;
      if (above == nullptr || printed.box.b <= above->t) {
        if (!held.empty() && !boxes.empty()) held.back().box = fk::enclosing(boxes);
        boxes.clear();
        fk::Region part;
        part.id = static_cast<int>(held.size());
        part.label = keying_label(page.before.at(item).label());
        held.push_back(std::move(part));
        item_of.push_back(item);
      }
      held.back().cells.push_back({run, printed.text, printed.box});
      boxes.push_back(printed.box);
      above = &printed.box;
    }
    held.back().box = fk::enclosing(boxes);
  }
  take_in_checkboxes(widgets, &held);
  std::vector<fk::Detection> detections;
  for (const fk::Region& region : held) detections.push_back({region.label, 1.0, region.box});

  // What each item holds once the page is settled, and the lines no item
  // holds. New items go by the list they join and the member they follow.
  std::map<int, std::vector<int>> settled;
  std::vector<std::vector<int>> loose;
  for (const fk::Region& region :
       fk::page_blocks(detections, cells, space.frame.display_width(),
                       space.frame.display_height())) {
    std::vector<int> block;
    for (const fk::TextCell& cell : region.cells) {
      const std::vector<int>& runs = lines[static_cast<size_t>(cell.index)];
      block.insert(block.end(), runs.begin(), runs.end());
    }
    if (block.empty()) continue;
    if (static_cast<size_t>(region.id) < item_of.size()) {
      std::vector<int>& all = settled[item_of[static_cast<size_t>(region.id)]];
      all.insert(all.end(), block.begin(), block.end());
    } else {
      loose.push_back(std::move(block));
    }
  }
  std::set<int> kept;
  for (const auto& [item, block] : settled) {
    kept.insert(item);
    std::vector<int> sorted = block;
    std::ranges::sort(sorted);
    if (sorted != page.runs_of.at(item)) {
      rewrite(page, item, block, mutable_text_base_of(document->mutable_texts(item)));
    }
  }
  std::map<std::pair<std::string, std::string>, std::vector<std::string>> added;
  for (const std::vector<int>& block : loose) {
    // A line of its own. Made of an area's words, the first takes its place.
    int source = page.runs[static_cast<size_t>(block.front())].item;
    for (const int run : block) {
      const int from = page.runs[static_cast<size_t>(run)].item;
      if (areas.contains(from) && !kept.contains(from)) {
        source = from;
        break;
      }
    }
    docv1::TextItemBase* base = nullptr;
    if (areas.contains(source) && kept.insert(source).second) {
      base = document->mutable_texts(source)->mutable_text()->mutable_base();
    } else {
      const std::string ref = std::string(kTexts) + std::to_string(document->texts_size());
      const auto where = place_after(document, source);
      base = document->add_texts()->mutable_text()->mutable_base();
      *base = page.before.at(source);
      base->set_self_ref(ref);
      base->mutable_parent()->set_ref(where.first);
      added[where].push_back(ref);
    }
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->clear_label_raw();
    base->clear_text();
    base->clear_orig();
    base->clear_prov();
    base->clear_spans();
    std::string text;
    for (const int run : block) {
      const int32_t shift = text.empty() ? 0 : code_points(text) + 1;
      text += (text.empty() ? "" : " ") + page.runs[static_cast<size_t>(run)].line.text;
      add_pieces(page.runs[static_cast<size_t>(run)], page.source(run), shift,
                 base->mutable_prov());
    }
    base->set_text(text);
    base->set_orig(text);
  }

  for (const auto& [item, runs] : page.runs_of) {
    if (kept.contains(item)) continue;
    docv1::TextItemBase* base = mutable_text_base_of(document->mutable_texts(item));
    base->clear_text();
    base->clear_orig();
    base->clear_prov();
    base->clear_spans();
    emptied->insert(std::string(kTexts) + std::to_string(item));
  }
  for (const auto& [where, refs] : added) {
    auto* siblings = children_of(document, where.first);
    if (siblings == nullptr) continue;
    google::protobuf::RepeatedPtrField<docv1::RefItem> children;
    for (const docv1::RefItem& child : *siblings) {
      *children.Add() = child;
      if (child.ref() != where.second) continue;
      for (const std::string& ref : refs) children.Add()->set_ref(ref);
    }
    siblings->Swap(&children);
  }
}

}  // namespace grparse::pdf_form
