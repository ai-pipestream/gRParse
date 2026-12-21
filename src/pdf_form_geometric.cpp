#include "grparse/pdf_form_geometric.h"

#include <algorithm>
#include <exception>
#include <format>
#include <map>
#include <optional>
#include <set>

#include "document_tree_edit.h"
#include "form_area_lines.h"
#include "form_braced_lines.h"
#include "form_cell_heads.h"
#include "form_keying/assign.h"
#include "form_keying/plan.h"
#include "form_keying_fold.h"
#include "form_keying_limits.h"
#include "form_keying_page.h"
#include "form_leader_ends.h"
#include "form_line_ends.h"
#include "form_page_body.h"
#include "form_page_items.h"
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

  std::set<int> numbers;
  for (const PdfPageWidgets* page : ordered) numbers.insert(page->page_number);
  std::map<int, pdf_form::PageItems> items_of = pdf_form::items_by_page(*document, numbers);
  pdf_form::PageBody body(document, numbers);

  const auto place = [&body](const std::optional<std::string>& region) {
    if (region.has_value()) body.add_last_region(*region);
  };

  const pdf_form::PageLimits limits = pdf_form::page_limits();
  std::set<std::string> removed;
  int before = 0;
  for (const PdfPageWidgets* page : ordered) {
    pdf_form::PageItems& items = items_of.at(page->page_number);
    if (page->page_number != before) items.begin(*document);
    before = page->page_number;
    body.open(page->page_number);
    if (const auto why = pdf_form::past_page_limit(*page, items.pieces(), limits)) {
      warnings.push_back(page_warning(
          page->page_number,
          "the keying abstained (skipped: " + *why + "); values are kept without keys"));
      const pdf_form::KeyingPage read = pdf_form::read_keying_widgets(*document, items, *page);
      const fk::Assignment assignment = fk::abstained(read.widgets, "skipped");
      const fk::Plan plan = fk::plan(assignment, read.regions);
      place(pdf_form::fold_keyed_page({*page, read, assignment, plan, engine, document}, &removed));
      continue;
    }
    const pdf_form::PageSpace space =
        pdf_form::page_space(*document, items, page->page_info);
    const pdf_form::PageWords words(page->text_cells, space);
    pdf_form::split_form_areas(document, items, space, words, &removed);
    const std::vector<fk::Box> fields = pdf_form::field_boxes(*page, space);
    pdf_form::cut_leader_ends(document, items, space, words, fields);
    pdf_form::join_line_ends(document, items, space, words, fields, &removed);
    pdf_form::join_braced_lines(document, items, space, words, &removed);
    pdf_form::join_cell_heads(document, items, space, words, fields,
                              pdf_form::printed_rule_boxes(*page, space), &removed);
    const pdf_form::KeyingPage read = pdf_form::read_keying_page(*document, items, *page);
    if (!page->text_cells_read) {
      warnings.push_back(page_warning(
          page->page_number,
          "the page's words were not read" + because(page->content_gap) +
              "; printed lines were formed from the document's own word boxes"));
      warnings.back().ran_out_of_time = page->content_timed_out;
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
        // HiGHS's words for its time_limit option, the only clock here.
        const bool timed_out = assignment.status.starts_with("Time limit reached");
        warnings.push_back(page_warning(
            page->page_number,
            "the keying abstained (" + assignment.status +
                (timed_out ? std::format("; its {} s limit for one page ran out",
                                         time_limit_seconds)
                           : "") +
                "); values outside tables are kept without keys"));
        warnings.back().ran_out_of_time = timed_out;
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
    place(pdf_form::fold_keyed_page({*page, read, assignment, plan, engine, document}, &removed));
  }
  body.restore();
  remove_text_items(document, removed);
  // A list whose every item became a key has nothing left to list.
  if (!removed.empty()) remove_empty_groups(document);
  return warnings;
}

}  // namespace grparse
