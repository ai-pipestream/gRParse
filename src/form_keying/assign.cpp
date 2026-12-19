#include "form_keying/assign.h"

#include <algorithm>
#include <format>
#include <map>

#include "form_keying/candidates.h"
#include "form_keying/column_heads.h"
#include "form_keying/entry_lines.h"
#include "form_keying/first_lines.h"
#include "form_keying/geometry.h"
#include "form_keying/grid_lines.h"
#include "form_keying/hint_heads.h"
#include "form_keying/inputs.h"
#include "form_keying/milp.h"
#include "form_keying/line_end_boxes.h"
#include "form_keying/numbered_boxes.h"
#include "form_keying/numbered_lines.h"
#include "form_keying/program.h"
#include "form_keying/symmetry.h"
#include "form_keying/tables.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// Checkboxes keyed by the text of the checkbox block drawn around them. The
// layout boxes a checkbox together with its label; a block holding exactly
// one value, a checkbox outside detected tables, is keyed by all of its
// text. The checkbox takes part in no other association, but the text stays
// in the search, so it can also key a field of the same row. A block with
// several values, text the layout also put in another block, or text
// without letters is left to the geometric candidates.
std::vector<Candidate> in_checkbox_blocks(const Inputs& read, std::span<const Region> regions) {
  std::vector<Candidate> keyed;
  std::map<int, int> times;
  for (const Region& region : regions) {
    if (region.label != Label::kCheckboxSelected && region.label != Label::kCheckboxUnselected) {
      continue;
    }
    // Held as a host paragraph holds its widgets: most of the value inside.
    int i = -1;
    int inside = 0;
    for (size_t v = 0; v < read.values.size(); ++v) {
      if (intersection_over_self(read.values[v].box, region.box) >= kWidgetCoverage) {
        i = static_cast<int>(v);
        ++inside;
      }
    }
    if (inside != 1) continue;
    const Value& value = read.values[i];
    if (!value.checkbox || value.scope.table.has_value()) continue;
    std::vector<int> atoms;
    bool shared = false;
    for (const auto& [atom, found_in] : read.sources) {
      if (std::ranges::any_of(found_in,
                              [&](const CellRef& ref) { return ref.first == region.id; })) {
        atoms.push_back(atom);
        shared = shared || found_in.size() > 1;
      }
    }
    if (atoms.empty() || shared) continue;
    for (size_t k = 0; k < read.key_texts.size(); ++k) {
      const KeyText& key_text = read.key_texts[k];
      if (key_text.atoms.sorted() != atoms || key_text.stack || key_text.scope != value.scope ||
          !lettered(key_text.text)) {
        continue;
      }
      // The side lets the sharing rules apply, as to any single key.
      Candidate candidate;
      candidate.members = {i};
      candidate.key = static_cast<int>(k);
      candidate.kind = Kind::kFieldKey;
      if (const auto facing = side_of(key_text.box, value.box)) candidate.side = facing->first;
      keyed.push_back(std::move(candidate));
      ++times[i];
    }
  }
  std::erase_if(keyed, [&](const Candidate& c) { return times[c.members.front()] != 1; });
  return keyed;
}

// No free-form key on this page; the table keys and cells still hold.
void abstain(std::vector<Candidate> candidates, std::string status, Assignment* assignment) {
  assignment->candidates = std::move(candidates);
  assignment->selected.clear();
  for (size_t i = 0; i < assignment->candidates.size(); ++i) {
    if (assignment->candidates[i].kind == Kind::kTableCell) {
      assignment->selected.push_back(static_cast<int>(i));
    }
  }
  assignment->status = std::move(status);
}

}  // namespace

Assignment assign(std::span<const Widget> widgets, std::span<const Region> regions,
                  const TableCells& table_cells, std::span<const Box> rules,
                  const AssignOptions& options) {
  const std::vector<Rule> printed = options.printed_breaks || options.first_lines ||
                                            options.line_end_boxes
                                         ? separate_rules(rules)
                                         : std::vector<Rule>{};
  const std::span<const Rule> breaks =
      options.printed_breaks ? std::span<const Rule>(printed) : std::span<const Rule>{};
  Inputs read =
      read_inputs(widgets, regions, table_cells, breaks, options.table_edges ? kTableEdge : 0.0);
  // Before the table cell keys join key_texts: blocks are keyed by layout text.
  std::vector<Candidate> in_blocks = in_checkbox_blocks(read, regions);

  Assignment assignment;
  assignment.values = std::move(read.values);
  assignment.key_texts = std::move(read.key_texts);
  assignment.sources = std::move(read.sources);
  assignment.painted_cells = std::move(read.painted_cells);
  assignment.h = read.h;
  const std::vector<Value>& values = assignment.values;
  std::vector<KeyText>& key_texts = assignment.key_texts;
  const auto keyed_in_tables = [&] {
    TableFields tables = table_fields(regions, table_cells, rules, values, &key_texts);
    assignment.slots = std::move(tables.slots);
    if (options.column_heads) {
      for (Candidate& field :
           column_head_fields(table_cells, rules, values, assignment.slots, options.row_labels,
                              &key_texts)) {
        tables.fields.push_back(std::move(field));
      }
    }
    return std::move(tables.fields);
  };

  if (key_texts.size() > kMaxKeyTexts || values.size() * key_texts.size() > kMaxKeyValuePairs) {
    std::string status = std::format("skipped: {} values x {} key texts exceed the page limit",
                                     values.size(), key_texts.size());
    abstain(keyed_in_tables(), std::move(status), &assignment);
    return assignment;
  }

  // A checkbox keyed by its block takes part in no other association.
  std::vector<bool> taken(values.size(), false);
  for (const Candidate& c : in_blocks) taken[c.members.front()] = true;
  // `pool` holds every candidate found, then the block keys; `proposed`
  // points at the ones still in play, in proposal order.
  const PrintedCells cells(rules);
  const Leaders leaders(key_texts, read.h);
  std::vector<Candidate> pool = candidates_for(values, key_texts, read.h,
                                               {.printed_across = options.printed_across,
                                                .passing_lines = options.passing_lines,
                                                .nearer_keys = options.nearer_keys,
                                                .option_entries = options.option_entries,
                                                .printed_cells =
                                                    options.printed_cells ? &cells : nullptr,
                                                .furniture_labels = options.furniture_labels,
                                                .label_blanks = options.label_blanks,
                                                .leaders =
                                                    options.leader_labels ? &leaders : nullptr,
                                                .option_labels = options.option_labels});
  const size_t found = pool.size();
  std::vector<int> proposed_index;
  for (size_t i = 0; i < found; ++i) {
    if (std::ranges::none_of(pool[i].members, [&](int m) { return taken[m]; })) {
      proposed_index.push_back(static_cast<int>(i));
    }
  }
  const auto view = [&pool](const std::vector<int>& indices) {
    std::vector<const Candidate*> pointers;
    pointers.reserve(indices.size());
    for (const int i : indices) pointers.push_back(&pool[i]);
    return pointers;
  };
  {
    // A decided alternating run fixes which key each of its values reads.
    const auto sides = sequences(values, key_texts, view(proposed_index), kNullCost, read.h);
    std::vector<Candidate*> marked;
    for (const int i : proposed_index) marked.push_back(&pool[i]);
    mark_sequences(marked, sides);
  }
  // Added once the runs are decided: a run's side does not apply to a block.
  for (Candidate& c : in_blocks) {
    proposed_index.push_back(static_cast<int>(pool.size()));
    pool.push_back(std::move(c));
  }
  // Values in detected tables are keyed from their own cells, outside the
  // free-form search: table text never competes with free-form keys.
  std::vector<Candidate> tables = keyed_in_tables();
  const std::vector<const Candidate*> proposed = view(proposed_index);
  const auto all_candidates = [&] {
    std::vector<Candidate> all;
    all.reserve(proposed.size() + tables.size());
    for (const Candidate* c : proposed) all.push_back(*c);
    for (Candidate& c : tables) all.push_back(std::move(c));
    return all;
  };

  // A candidate worse than leaving all its members blank cannot help: all
  // remaining interactions are penalties. The full list stays for diagnostics.
  const std::vector<int> active = active_candidates(proposed);
  if (active.size() > kMaxActiveCandidates) {
    abstain(all_candidates(),
            std::format("skipped: {} candidates exceed the page limit", active.size()),
            &assignment);
    return assignment;
  }
  assignment.program = build_program(
      active, proposed, values, key_texts, read.h, taken,
      {.printed_sides = options.printed_sides,
       .printed_across = options.printed_across,
       .parts = options.parts,
       .label_runs = options.label_runs,
       .printed_cells = options.printed_cells ? &cells : nullptr,
       .compact = options.compact_program});
  std::vector<int> selected;
  if (!assignment.program.costs.empty()) {
    const MilpResult result = solve_program(assignment.program, options.time_limit_seconds,
                                            !options.compact_program);
    if (!result.optimal) {
      // Abstain on timeout: no unsupported confidence claims about a
      // partial solution and no missing native values.
      abstain(all_candidates(), result.message, &assignment);
      return assignment;
    }
    for (size_t column = 0; column < active.size(); ++column) {
      if (result.x[column] > 0.5) selected.push_back(active[column]);
    }
    // A hint never moves a key: a boxed checkbox's header comes from its
    // geometric candidates, even though they took no part in the search.
    std::vector<Candidate*> chosen;
    for (const int i : selected) chosen.push_back(&pool[proposed_index[i]]);
    std::vector<const Candidate*> everything;
    for (const Candidate& c : pool) everything.push_back(&c);
    add_hints(chosen, everything, values, kNullCost);
  }
  for (size_t i = 0; i < tables.size(); ++i) {
    selected.push_back(static_cast<int>(proposed.size() + i));
  }
  assignment.candidates = all_candidates();
  assignment.selected = std::move(selected);
  assignment.status = "optimal";
  if (options.grid_lines) name_grid_lines(&assignment);
  if (options.numbered_lines) name_numbered_lines(regions, &assignment);
  // Before the steps that give a field a text no other field uses: a hint
  // that is no head uses none.
  if (options.hint_heads) keep_heads(&assignment);
  if (options.numbered_boxes) name_numbered_boxes(regions, &assignment);
  if (options.line_end_boxes) name_line_end_boxes(regions, printed, &assignment);
  if (options.first_lines) name_first_lines(printed, &assignment);
  if (options.entry_lines) name_entry_lines(&assignment);
  return assignment;
}

Assignment abstained(std::span<const Widget> widgets, std::string status) {
  Inputs read = read_inputs(widgets, {}, {}, {}, 0.0);
  Assignment assignment;
  assignment.values = std::move(read.values);
  assignment.h = read.h;
  assignment.status = std::move(status);
  return assignment;
}

}  // namespace grparse::form_keying
