// The repair pass: which repairs run and in what order, and the process's
// counters. The furniture, hyphenation and continuation repairs are in
// document_repair/.

#include "grparse/document_repair.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <print>
#include <string>

#include "grparse/document_reading_order.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/paragraph_split.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

RepairReport repair_document(docv1::Document* document, const RepairOptions& options) {
  RepairReport report;
  if (options.demote_running_furniture) {
    report.furniture_demoted =
        demote_running_furniture(document, options, &report.furniture_patterns);
  }
  if (options.split_paragraphs) {
    report.headings_split = split_run_in_headings(document, options.geometry_collectors);
    report.form_rows_split = split_form_rows(document, options.geometry_collectors);
  }
  if (options.infer_heading_hierarchy) {
    HeadingOptions headings;
    headings.geometry_collectors = options.geometry_collectors;
    const HeadingReport outcome = grparse::infer_heading_hierarchy(document, headings);
    report.titles_merged = outcome.titles_merged;
    report.titles_promoted = outcome.titles_promoted;
    report.heading_levels_assigned = outcome.levels_assigned;
    report.headings_demoted = outcome.headings_demoted;
  }
  if (options.order_body_by_geometry) {
    BodyOrderOptions order;
    order.geometry_collectors = options.geometry_collectors;
    const BodyOrderReport outcome = grparse::order_body_by_geometry(document, order);
    report.body_items_reordered = outcome.items_moved;
    report.pages_reordered = outcome.pages_reordered;
  }
  if (options.merge_continuations) {
    report.paragraphs_merged = merge_continuations(document, options);
  }
  if (options.rejoin_hyphenation) {
    const HyphenationCounts counts = rejoin_hyphenation(document, options.line_joined_collectors);
    report.hyphens_rejoined = counts.rejoined;
    report.soft_hyphens_removed = counts.soft_hyphens_removed;
  }
  // The structural repairs run last: they move references between trees
  // and arenas, and every text repair above reads the tree as producers
  // and the demotion left it.
  if (options.migrate_furniture_tree) {
    report.furniture_tree_migrated = migrate_furniture_tree(document);
  }
  if (options.repair_referenced_orphans) {
    report.orphans_repaired = repair_referenced_orphans(document);
  }
  if (options.wrap_list_children) {
    report.list_children_wrapped = wrap_list_children(document);
  }
  if (options.remove_empty_groups) {
    report.empty_groups_removed = remove_empty_groups(document);
  }
  // The migration places furniture by page; a body whose order the geometry
  // pass owns puts it where that pass puts every furniture item, so the
  // next run finds the order already settled.
  if (report.furniture_tree_migrated > 0 && options.order_body_by_geometry) {
    BodyOrderOptions order;
    order.geometry_collectors = options.geometry_collectors;
    const BodyOrderReport outcome = grparse::order_body_by_geometry(document, order);
    report.body_items_reordered += outcome.items_moved;
    report.pages_reordered = std::max(report.pages_reordered, outcome.pages_reordered);
  }
  return report;
}

namespace {

struct RepairCounters {
  std::atomic<uint64_t> furniture_demoted{0};
  std::atomic<uint64_t> hyphens_rejoined{0};
  std::atomic<uint64_t> paragraphs_merged{0};
  std::atomic<uint64_t> titles_merged{0};
  std::atomic<uint64_t> heading_levels_assigned{0};
  std::atomic<uint64_t> body_items_reordered{0};
  std::atomic<uint64_t> headings_split{0};
  std::atomic<uint64_t> headings_demoted{0};
  std::atomic<uint64_t> form_rows_split{0};
  std::atomic<uint64_t> furniture_tree_migrated{0};
  std::atomic<uint64_t> orphans_repaired{0};
  std::atomic<uint64_t> list_children_wrapped{0};
  std::atomic<uint64_t> empty_groups_removed{0};
};

RepairCounters& counters() {
  static RepairCounters instance;
  return instance;
}

}  // namespace

RepairReport run_repair_pass(docv1::Document* document, const RepairOptions& options) {
  RepairReport report = repair_document(document, options);
  auto& totals = counters();
  totals.furniture_demoted.fetch_add(static_cast<uint64_t>(report.furniture_demoted),
                                     std::memory_order_relaxed);
  totals.hyphens_rejoined.fetch_add(
      static_cast<uint64_t>(report.hyphens_rejoined + report.soft_hyphens_removed),
      std::memory_order_relaxed);
  totals.paragraphs_merged.fetch_add(static_cast<uint64_t>(report.paragraphs_merged),
                                     std::memory_order_relaxed);
  totals.titles_merged.fetch_add(static_cast<uint64_t>(report.titles_merged),
                                 std::memory_order_relaxed);
  totals.heading_levels_assigned.fetch_add(
      static_cast<uint64_t>(report.heading_levels_assigned), std::memory_order_relaxed);
  totals.body_items_reordered.fetch_add(static_cast<uint64_t>(report.body_items_reordered),
                                        std::memory_order_relaxed);
  totals.headings_split.fetch_add(static_cast<uint64_t>(report.headings_split),
                                  std::memory_order_relaxed);
  totals.headings_demoted.fetch_add(static_cast<uint64_t>(report.headings_demoted),
                                    std::memory_order_relaxed);
  totals.form_rows_split.fetch_add(static_cast<uint64_t>(report.form_rows_split),
                                   std::memory_order_relaxed);
  totals.furniture_tree_migrated.fetch_add(static_cast<uint64_t>(report.furniture_tree_migrated),
                                           std::memory_order_relaxed);
  totals.orphans_repaired.fetch_add(static_cast<uint64_t>(report.orphans_repaired),
                                    std::memory_order_relaxed);
  totals.list_children_wrapped.fetch_add(static_cast<uint64_t>(report.list_children_wrapped),
                                         std::memory_order_relaxed);
  totals.empty_groups_removed.fetch_add(static_cast<uint64_t>(report.empty_groups_removed),
                                        std::memory_order_relaxed);
  if (options.log_report && report.changed_anything()) {
    std::string patterns;
    for (const auto& pattern : report.furniture_patterns) {
      if (!patterns.empty()) patterns += ", ";
      patterns += '"' + pattern + '"';
    }
    std::println("gRParse repair: {} furniture demoted [{}], {} hyphens rejoined, {} soft hyphens "
                 "removed, {} paragraphs merged, {} title lines merged, {} titles promoted, {} "
                 "heading levels assigned, {} headings demoted, {} run-in headings split, {} form "
                 "rows split, {} body items reordered on {} pages, {} furniture tree children "
                 "migrated, {} orphans repaired, {} list children wrapped, {} empty groups "
                 "removed ({})",
                 report.furniture_demoted, patterns, report.hyphens_rejoined,
                 report.soft_hyphens_removed, report.paragraphs_merged, report.titles_merged,
                 report.titles_promoted, report.heading_levels_assigned, report.headings_demoted,
                 report.headings_split, report.form_rows_split, report.body_items_reordered,
                 report.pages_reordered, report.furniture_tree_migrated, report.orphans_repaired,
                 report.list_children_wrapped, report.empty_groups_removed, document->name());
  }
  return report;
}

RepairTotals repair_totals() {
  const auto& totals = counters();
  return RepairTotals{
      .furniture_demoted = totals.furniture_demoted.load(std::memory_order_relaxed),
      .hyphens_rejoined = totals.hyphens_rejoined.load(std::memory_order_relaxed),
      .paragraphs_merged = totals.paragraphs_merged.load(std::memory_order_relaxed),
      .titles_merged = totals.titles_merged.load(std::memory_order_relaxed),
      .heading_levels_assigned = totals.heading_levels_assigned.load(std::memory_order_relaxed),
      .body_items_reordered = totals.body_items_reordered.load(std::memory_order_relaxed),
      .headings_split = totals.headings_split.load(std::memory_order_relaxed),
      .headings_demoted = totals.headings_demoted.load(std::memory_order_relaxed),
      .form_rows_split = totals.form_rows_split.load(std::memory_order_relaxed),
      .furniture_tree_migrated = totals.furniture_tree_migrated.load(std::memory_order_relaxed),
      .orphans_repaired = totals.orphans_repaired.load(std::memory_order_relaxed),
      .list_children_wrapped = totals.list_children_wrapped.load(std::memory_order_relaxed),
      .empty_groups_removed = totals.empty_groups_removed.load(std::memory_order_relaxed),
  };
}

}  // namespace grparse
