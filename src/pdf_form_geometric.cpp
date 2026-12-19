#include "grparse/pdf_form_geometric.h"

#include <algorithm>
#include <exception>
#include <format>
#include <set>

#include "document_tree_edit.h"
#include "form_area_lines.h"
#include "form_braced_lines.h"
#include "form_cell_heads.h"
#include "form_keying/assign.h"
#include "form_keying/plan.h"
#include "form_keying_fold.h"
#include "form_keying_page.h"
#include "form_leader_ends.h"
#include "form_line_ends.h"
#include "grparse/document_repair.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

Warning page_warning(int page, std::string message) {
  Warning warning(docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE,
                  "form field keying, page " + std::to_string(page) + ": " + message);
  warning.page_no = page;
  return warning;
}

std::string because(const std::string& gap) { return gap.empty() ? "" : " (" + gap + ")"; }

// A page the fold does not read at all. Reading a page pairs its widgets
// with its words (the words printed inside a widget, the filled values a
// widget paints), and the keying compares every value with every other;
// its own limits (kMaxKeyTexts, kMaxKeyValuePairs, kMaxActiveCandidates,
// the solver's time) apply only after that. Past these bounds, about seven
// times the largest page of the 13 recorded forms (132 widgets, 1,721
// words, 160,000 pairs), the page is not read and its widgets keep no key,
// so a hostile page costs no more than one at the bounds (under a second
// before the solver, whose time is limited).
constexpr size_t kMaxPageWidgets = 1'000;
constexpr size_t kMaxPageWords = 12'000;
constexpr size_t kMaxPageWidgetWords = 2'000'000;

bool past_page_limit(const PdfPageWidgets& page) {
  const size_t widgets = page.fields.size();
  const size_t words = page.text_cells.size();
  return widgets > kMaxPageWidgets || words > kMaxPageWords ||
         widgets * words > kMaxPageWidgetWords;
}

}  // namespace

std::vector<Warning> fold_pdf_form_widgets_geometric(const std::vector<PdfPageWidgets>& pages,
                                                     const std::string& engine,
                                                     docv1::Document* document,
                                                     double time_limit_seconds) {
  std::vector<Warning> warnings;
  if (document == nullptr) return warnings;
  std::vector<const PdfPageWidgets*> ordered;
  for (const auto& page : pages) {
    if (page.page_number > 0 && !page.fields.empty()) ordered.push_back(&page);
  }
  std::stable_sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
    return a->page_number < b->page_number;
  });

  std::set<std::string> removed;
  for (const PdfPageWidgets* page : ordered) {
    if (past_page_limit(*page)) {
      warnings.push_back(page_warning(
          page->page_number, std::format("the keying abstained (skipped: {} widgets x {} words "
                                         "exceed the page limit); values are kept without keys",
                                         page->fields.size(), page->text_cells.size())));
      const pdf_form::KeyingPage read = pdf_form::read_keying_widgets(*document, *page);
      const fk::Assignment assignment = fk::abstained(read.widgets, "skipped");
      const fk::Plan plan = fk::plan(assignment, read.regions);
      pdf_form::fold_keyed_page({*page, read, assignment, plan, engine, document}, &removed);
      continue;
    }
    const pdf_form::PageSpace space =
        pdf_form::page_space(*document, page->page_number, page->page_info);
    const pdf_form::PageWords words(page->text_cells, space);
    pdf_form::split_form_areas(document, page->page_number, space, words, &removed);
    const std::vector<fk::Box> fields = pdf_form::field_boxes(*page, space);
    pdf_form::cut_leader_ends(document, page->page_number, space, words, fields);
    pdf_form::join_line_ends(document, page->page_number, space, words, fields, &removed);
    pdf_form::join_braced_lines(document, page->page_number, space, words, &removed);
    pdf_form::join_cell_heads(document, page->page_number, space, words, fields,
                              pdf_form::printed_rule_boxes(*page, space), &removed);
    const pdf_form::KeyingPage read = pdf_form::read_keying_page(*document, *page);
    if (!page->text_cells_read) {
      warnings.push_back(page_warning(
          page->page_number,
          "the page's words were not read" + because(page->content_gap) +
              "; printed lines were formed from the document's own word boxes"));
    }
    if (!page->shapes_read) {
      warnings.push_back(page_warning(
          page->page_number,
          "the page's printed rules were not read" + because(page->content_gap) + "; " +
              (read.table_cells.empty() ? ""
                                        : "values in its tables were placed by the detected "
                                          "table cells alone, and ") +
              "no label was matched to its field by the cell printed around them"));
    }
    fk::Assignment assignment;
    try {
      assignment = fk::assign(read.widgets, read.regions, read.table_cells, read.rules,
                              {.time_limit_seconds = time_limit_seconds,
                               .column_heads = true,
                               .printed_sides = true,
                               .printed_across = true,
                               .passing_lines = true,
                               .nearer_keys = true,
                               .parts = true,
                               .option_entries = true,
                               .numbered_lines = true,
                               .printed_cells = true,
                               .entry_lines = true,
                               .printed_breaks = true,
                               .furniture_labels = true,
                               .grid_lines = true,
                               .label_blanks = true,
                               .row_labels = true,
                               .table_edges = true,
                               .label_runs = true,
                               .leader_labels = true,
                               .hint_heads = true,
                               .option_labels = true,
                               .first_lines = true,
                               .numbered_boxes = true,
                               .line_end_boxes = true,
                               .compact_program = true});
      if (assignment.status != "optimal") {
        warnings.push_back(page_warning(
            page->page_number, "the keying abstained (" + assignment.status +
                                   "); values outside tables are kept without keys"));
      }
    } catch (const std::exception& error) {
      // No keys for this page, and its values all the same: without regions
      // there is nothing to choose and nothing to solve.
      warnings.push_back(page_warning(
          page->page_number,
          std::string("the keying failed (") + error.what() + "); values are kept without keys"));
      assignment = fk::assign(read.widgets, {}, {}, {});
    }
    const fk::Plan plan = fk::plan(assignment, read.regions);
    pdf_form::fold_keyed_page({*page, read, assignment, plan, engine, document}, &removed);
  }
  remove_text_items(document, removed);
  // A list whose every item became a key has nothing left to list.
  if (!removed.empty()) remove_empty_groups(document);
  return warnings;
}

}  // namespace grparse
