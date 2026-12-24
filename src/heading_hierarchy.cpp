// The pass over a document: which items are headings, the title lines merged,
// and the levels written back. How the levels are found is in
// heading_hierarchy/.

#include "grparse/heading_hierarchy.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/document_geometry.h"
#include "grparse/document_repair.h"
#include "heading_hierarchy/heading_common.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace headings;

namespace {

struct Candidate {
  int arena_index = 0;
  HeaderHeight header;
};

bool from_geometry_collectors(const docv1::TextItemBase& base, const HeadingOptions& options) {
  if (base.source().empty()) return false;
  return std::ranges::all_of(base.source(), [&options](const docv1::SourceType& source) {
    return source.has_collector() &&
           std::ranges::find(options.geometry_collectors, source.collector().collector()) !=
               options.geometry_collectors.end();
  });
}

bool eligible(const docv1::SectionHeaderItem& item, const HeadingOptions& options) {
  return item.level() <= 0 || from_geometry_collectors(item.base(), options);
}

bool has_title_item(const docv1::Document& document) {
  return std::ranges::any_of(document.texts(), [](const docv1::BaseTextItem& item) {
    return item.item_case() == docv1::BaseTextItem::kTitle;
  });
}

// A geometry collector's heading that reads as prose goes back to being a
// TEXT item, keeping everything its base carried.
int demote_prose_headings(docv1::Document* document, const HeadingOptions& options) {
  int demoted = 0;
  if (options.geometry_collectors.empty()) return 0;
  for (auto& item : *document->mutable_texts()) {
    if (item.item_case() != docv1::BaseTextItem::kSectionHeader) continue;
    const auto& header = item.section_header();
    if (!from_geometry_collectors(header.base(), options)) continue;
    if (!heading_reads_as_prose(header.base().text())) continue;
    docv1::TextItemBase base = std::move(*item.mutable_section_header()->mutable_base());
    item.clear_section_header();
    base.set_label(docv1::DOC_ITEM_LABEL_TEXT);
    *item.mutable_text()->mutable_base() = std::move(base);
    ++demoted;
  }
  return demoted;
}

// The title heading becomes the document's TitleItem.
void promote_to_title(docv1::BaseTextItem* item) {
  docv1::TextItemBase base = std::move(*item->mutable_section_header()->mutable_base());
  item->clear_section_header();
  base.set_label(docv1::DOC_ITEM_LABEL_TITLE);
  *item->mutable_title()->mutable_base() = std::move(base);
}

double median_line_height(const docv1::TextItemBase& base) {
  std::vector<double> heights;
  for (const auto& provenance : base.prov()) {
    const double height = std::abs(provenance.bbox().b() - provenance.bbox().t());
    if (height > 0) heights.push_back(height);
  }
  return median_of(std::move(heights));
}

double median_font_size(const docv1::TextItemBase& base) {
  std::vector<double> sizes;
  for (const auto& run : base.spans()) {
    if (run.has_font_size_pt() && run.font_size_pt() > 0) sizes.push_back(run.font_size_pt());
  }
  return median_of(std::move(sizes));
}

// A heading is bold (italic) when its item formatting says so or most of
// its styled runs do.
void fill_font_style(const docv1::TextItemBase& base, HeaderHeight* entry) {
  int styled = 0;
  int bold = 0;
  int italic = 0;
  for (const auto& span : base.spans()) {
    if (!span.has_formatting() && span.font_family().empty()) continue;
    ++styled;
    if (span.formatting().bold()) ++bold;
    if (span.formatting().italic()) ++italic;
  }
  if (base.has_formatting()) {
    entry->has_font_style = true;
    entry->bold = base.formatting().bold();
    entry->italic = base.formatting().italic();
  }
  if (styled > 0) {
    entry->has_font_style = true;
    entry->bold = entry->bold || bold * 2 > styled;
    entry->italic = entry->italic || italic * 2 > styled;
  }
}

std::vector<Candidate> candidates(const docv1::Document& document, const HeadingOptions& options) {
  const std::map<int, double> heights = document_page_heights(document);
  std::vector<Candidate> found;
  for (int index = 0; index < document.texts_size(); ++index) {
    const auto& item = document.texts(index);
    if (item.item_case() != docv1::BaseTextItem::kSectionHeader) continue;
    const auto& header = item.section_header();
    if (!eligible(header, options)) continue;
    HeaderHeight entry;
    entry.self_ref = header.base().self_ref().empty() ? "#/texts/" + std::to_string(index)
                                                      : header.base().self_ref();
    entry.height = median_line_height(header.base());
    entry.font_size = median_font_size(header.base());
    entry.text = header.base().text();
    fill_font_style(header.base(), &entry);
    if (const auto placement = provenance_placement(header.base().prov(), heights)) {
      entry.page = placement->page;
      entry.top = placement->box.top;
      entry.bottom = placement->box.bottom;
    } else {
      entry.page = first_page_of(header.base().prov());
    }
    found.push_back({index, std::move(entry)});
  }
  return found;
}

std::vector<HeaderHeight> headers_of(const std::vector<Candidate>& found) {
  std::vector<HeaderHeight> headers;
  headers.reserve(found.size());
  for (const auto& candidate : found) headers.push_back(candidate.header);
  return headers;
}

int64_t codepoint_count(std::string_view text) {
  int64_t count = 0;
  for (const unsigned char byte : text) {
    if ((byte & 0xC0U) != 0x80U) ++count;
  }
  return count;
}

// The tail's text and provenance folded into the head, spans and charspans
// shifted past the head's text and the joining space, less the leading
// whitespace trimmed from the tail. Their ranges count code points, a span's
// in the text and a charspan's in the text as it was read.
void fold_title_line(docv1::TextItemBase* head, docv1::TextItemBase* tail) {
  keep_links_on_their_words(head, tail);
  const std::string head_text(trim_right(head->text()));
  const std::string tail_text(trim_left(tail->text()));
  const int64_t shift = codepoint_count(head_text) + 1 -
                        (codepoint_count(tail->text()) - codepoint_count(tail_text));
  int64_t shift_as_read = shift;
  head->set_text(head_text + " " + tail_text);
  if (!head->orig().empty() || !tail->orig().empty()) {
    const std::string head_orig(trim_right(head->orig().empty() ? head_text : head->orig()));
    const std::string& read = tail->orig().empty() ? tail->text() : tail->orig();
    const std::string tail_orig(trim_left(read));
    shift_as_read = codepoint_count(head_orig) + 1 -
                    (codepoint_count(read) - codepoint_count(tail_orig));
    head->set_orig(head_orig + " " + tail_orig);
  }
  for (auto& entry : *tail->mutable_prov()) {
    if (entry.has_charspan()) {
      auto* charspan = entry.mutable_charspan();
      charspan->set_start(static_cast<int32_t>(charspan->start() + shift_as_read));
      charspan->set_end(static_cast<int32_t>(charspan->end() + shift_as_read));
    }
    *head->add_prov() = std::move(entry);
  }
  for (auto& span : *tail->mutable_spans()) {
    auto* range = span.mutable_range();
    range->set_start(static_cast<int32_t>(range->start() + shift));
    range->set_end(static_cast<int32_t>(range->end() + shift));
    *head->add_spans() = std::move(span);
  }
}

// Merges the title lines that are consecutive direct body children into
// the first of them. Returns the number of lines folded away.
int merge_title_lines(docv1::Document* document, const std::vector<Candidate>& found,
                      const std::vector<std::string>& lines) {
  if (lines.size() < 2) return 0;
  std::map<std::string, int> body_position;
  for (int index = 0; index < document->body().children_size(); ++index) {
    body_position.emplace(document->body().children(index).ref(), index);
  }
  std::map<std::string, int> arena_index;
  for (const auto& candidate : found) arena_index.emplace(candidate.header.self_ref, candidate.arena_index);
  const auto head_position = body_position.find(lines.front());
  const auto head_index = arena_index.find(lines.front());
  if (head_position == body_position.end() || head_index == arena_index.end()) return 0;
  auto* head = document->mutable_texts(head_index->second)->mutable_section_header()->mutable_base();
  std::map<std::string, std::string> absorbed_by;
  int expected = head_position->second + 1;
  for (size_t line = 1; line < lines.size(); ++line) {
    const auto position = body_position.find(lines[line]);
    const auto index = arena_index.find(lines[line]);
    if (position == body_position.end() || index == arena_index.end() ||
        position->second != expected) {
      break;
    }
    fold_title_line(head, document->mutable_texts(index->second)->mutable_section_header()->mutable_base());
    absorbed_by[lines[line]] = lines.front();
    ++expected;
  }
  if (!absorbed_by.empty()) retire_text_items(document, absorbed_by);
  return static_cast<int>(absorbed_by.size());
}

}  // namespace

HeadingReport infer_heading_hierarchy(docv1::Document* document, const HeadingOptions& options) {
  HeadingReport report;
  if (document == nullptr) return report;
  report.headings_demoted = demote_prose_headings(document, options);
  std::vector<Candidate> found = candidates(*document, options);
  if (found.empty()) return report;
  // A document that already has a title (a structural producer's, or this
  // pass's on an earlier run) elects no second one.
  if (!has_title_item(*document)) {
    std::vector<std::string> title = title_lines(headers_of(found), options);
    if (options.merge_title_lines && title.size() > 1) {
      report.titles_merged = merge_title_lines(document, found, title);
      if (report.titles_merged > 0) {
        found = candidates(*document, options);
        title = title_lines(headers_of(found), options);
      }
    }
    if (title.size() == 1) {
      for (const auto& candidate : found) {
        if (candidate.header.self_ref != title.front()) continue;
        promote_to_title(document->mutable_texts(candidate.arena_index));
        ++report.titles_promoted;
      }
      found = candidates(*document, options);
    }
  }
  auto levels = infer_heading_levels(headers_of(found), options);
  for (const auto& [self_ref, level] :
       bookmark_levels(headers_of(found), document->outline(), options)) {
    levels[self_ref] = level;
    ++report.levels_from_bookmarks;
  }
  for (const auto& candidate : found) {
    const auto level = levels.find(candidate.header.self_ref);
    if (level == levels.end()) continue;
    auto* header = document->mutable_texts(candidate.arena_index)->mutable_section_header();
    if (header->level() == level->second) continue;
    header->set_level(level->second);
    ++report.levels_assigned;
  }
  return report;
}

}  // namespace grparse
