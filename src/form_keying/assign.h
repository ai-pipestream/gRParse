#pragma once

// Geometric association of native AcroForm widget values with printed keys
// (FORM_FIELD_KEYING_GEOMETRIC).

#include <span>
#include <string>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Page size limits. A page beyond them keeps its table keys and leaves
// free-form values unkeyed, as a solver timeout does.
inline constexpr size_t kMaxKeyValuePairs = 1'000'000;
inline constexpr size_t kMaxActiveCandidates = 1000;
// Box comparisons the search for candidates may take (SearchSteps): about a
// second of them, and eighteen times what the largest of the recorded real
// forms takes.
inline constexpr size_t kMaxSearchSteps = 500'000'000;
// Seconds the solver may spend on one page. A page that needs longer keeps
// its table keys only, so on a page near the limit the answer depends on how
// fast and how busy the machine is; that is the reference's behaviour too.
inline constexpr double kTimeLimitSeconds = 10.0;

struct AssignOptions {
  // The parity test raises it, so a slow machine still reaches the optimum
  // the fixture recorded.
  double time_limit_seconds = kTimeLimitSeconds;
  // A value in a detected table that its own cell does not name takes the
  // head of its column as its key (column_heads.h). Off, the reference's
  // rule holds alone: such a value has no key.
  bool column_heads = false;
  // Aligned neighbours that read their keys from different sides pay a
  // small cost, so that a field with a choice follows the fields around it.
  // Where neither neighbour has a choice (each has keys on one side only,
  // as a check box inside its own label has) the difference is printed, not
  // chosen, and the cost can only take a key away: a lone check box at the
  // end of a line, between rows of Yes and No boxes, went without the line
  // that names it. On, such a pair pays nothing. Off, the reference's rule
  // holds alone.
  bool printed_sides = false;
  // A text printed inside a field keys that field alone, so of the boxes a
  // text is printed across ("MM / DD / YYYY" over the three boxes of a
  // date) one takes it and the others go without or take a neighbour's
  // label. On, a text with a word inside a field (Widget::printed) is
  // inside that field, and the fields of one kind on one printed line that
  // each hold a word of it share it. Off, the reference's rule holds alone.
  bool printed_across = false;
  // A text touching a field from above or below is in the field's own
  // printed cell, which is true of the label set in the corner of a boxed
  // field and not of a line of running text that passes over a blank: the
  // blank after "(b) the part used for business:" took the line above it.
  // On, such a text is the cell's own only when it starts no farther than
  // three line heights left of the field. Off, the reference's rule holds
  // alone.
  bool passing_lines = false;
  // The distance cost stops growing at about six line heights, so two
  // labels farther than that on one side cost the same and the solver
  // takes either: a note in the margin for the line's own label. On, the
  // nearer of two such labels costs a little less. Off, the reference's
  // rule holds alone.
  bool nearer_keys = false;
  // One key names one field or a row of like-sized fields, so of the boxes
  // of one amount (dollars and cents) one takes the line's label and the
  // other goes without. On, text boxes set side by side on one line, no
  // farther apart than they are tall and with no lettered label of their
  // own over them, share a key that reaches them from the same side. Off,
  // the reference's rule holds alone.
  bool parts = false;
  // A check box option often takes an entry: "Other (see instructions)"
  // and a blank after it on the line. The blank is left of nothing but that
  // label, which costs it a cell, and a paragraph that ends over the blank
  // can cost less. On, a text field that starts on a check box label's
  // line no farther than two line heights after the label is in the
  // label's own printed cell. Off, the reference's rule holds alone.
  bool option_entries = false;
  // A numbered line ends in its number, printed again before the line's
  // box, and the box is keyed by that number alone ("1a"). On, a field
  // keyed by such a number takes the line it repeats, with the number as
  // its last words (numbered_lines.h); the program and its optimum are the
  // same either way. Off, the reference's rule holds alone.
  bool numbered_lines = false;
  // A text touching a field from above or below is in the field's cell,
  // and a text farther off is not, wherever the form's own rules put them:
  // a label set under the top rule of a ruled line, with the field on the
  // line's lower rule and the next line's label right under that rule, lost
  // its field to that next label. On, a text over or under a field in one
  // printed cell with it (printed_cells.h) is in the field's cell when the
  // cell's fields all stand on that field's line, at any distance; the
  // head of a cell that one rule divides into the head's tier and the
  // fields' names every field of that tier, and those fields share it. The
  // cells are read from `rules`. Off, the reference's rule holds alone.
  bool printed_cells = false;
  // An entry of several lines is a field per line, and only the first
  // stands by the label: the address line under "Name and address" went
  // without a key or took the sentence printed under it. On, a text field
  // set right under another as the next line of its entry, with no text
  // on its own line, takes the key of the entry's first line
  // (entry_lines.h); the program and its optimum are the same either way.
  // Off, the reference's rule holds alone.
  bool entry_lines = false;
  // A key the layout split into one block per line is joined back from
  // lines set right under one another, and a rule the form printed
  // between two such lines says they are not one key: a note over a ruled
  // section and the label of the section's first field became one key, and
  // the field was named by the note. On, two lines with a printed rule
  // between them that runs past both ends of both stay two keys. The
  // rules are read from `rules`. Off, the reference's rule holds alone.
  bool printed_breaks = false;
  // The layout takes what is printed at the head and the foot of a page
  // for page furniture, and furniture is weak evidence for a key: it costs
  // as much as no key at all. A form that repeats its name line at the
  // head of each page prints a label there, and its field was named by
  // the heading under it. On, a page header or footer set over a field in
  // the field's own cell (touching it, or in one printed cell with it) is
  // a label like any other text. Off, the reference's rule holds alone.
  bool furniture_labels = false;
  // In a grid of like fields a head set right over the first row touches
  // that row's fields, and they took the head as key and the row's label
  // as hint while the rows under it took their label as key and the head
  // as hint. On, a field keyed by a head that the other fields of the
  // head's line carry as their hint is named like them, by its hint, with
  // the head as its hint (grid_lines.h); the program and its optimum are
  // the same either way. Off, the reference's rule holds alone.
  bool grid_lines = false;
  // A label and its blank on one line ("PTIN ____") are the plainest
  // pair a form prints, and a text beside a field costs a cell where a
  // text touching the field from above costs none: the blank took the page
  // number or a neighbour's label printed right over it. On, a text field
  // that starts on a whole label's line no farther than two line heights
  // after the label is in that label's cell; one line of a longer label
  // is not a whole label, and a field beside an earlier line of a text
  // set in several lines (a margin text down the side of a block of
  // fields) does not follow that text. A blank set in parts (a date in three boxes,
  // dollars and cents) is in that cell with every box: the reach is
  // measured to the first of the text fields that stand side by side on
  // the line, each no farther from the next than they are tall. Off, the
  // reference's rule holds alone.
  bool label_blanks = false;
  // With column_heads: a table value that its own cell does not name is
  // named by the label that begins its row, when the row has one, and the
  // head of its column is then its hint (column_heads.h); plan() keeps
  // that hint. Off, such a value has the head of its column as its key.
  bool row_labels = false;
  // A field is in a detected table when it overlaps the table's box at
  // all, and a field in a table is named by the table alone: one that
  // only touches the table's edge, by the width of a rule, lay in no cell
  // and was offered no label of the page either. On, a field that reaches
  // no more than a point into a table's box is outside the table
  // (inputs.h). Off, the reference's rule holds alone.
  bool table_edges = false;
  // One label can name several blanks on its line ("name and phone number
  // ____ ____"; a line with a write-in blank and the amount box at its
  // end), and the program let one text key one line of like fields only:
  // the second blank, of another size, was left without a key. On, the
  // text boxes of one line that read one label from the left share it
  // when no lettered text is printed between them and neither has a
  // caption of its own, a text that ends within a line height over it.
  // Off, the reference's rule holds alone.
  bool label_runs = false;
  // A leader of dots carries the eye from the end of a line's text to the
  // box the line asks for, and the last line of a page is sometimes taken
  // for the page's footer by the layout: its box then went without a key,
  // furniture costing as much as no key at all. On, a page header or
  // footer that a leader ties to a field on its line (dots from the end
  // of the text to the field, leaders.h) is a label like any other text.
  // Off, the reference's rule holds alone.
  bool leader_labels = false;
  // A field in a grid of like fields carries the nearest aligned text
  // across the other axis as its hint, and on a page that is not a grid
  // all over that text is often no head: the label of the line printed
  // over a column of amounts, a text under or after the fields, a line
  // that runs across the page. On, a hint stays only where it is the head
  // of the field's row or column (it stands over or before the field, is
  // no other field's label, and over a blank reaches no farther than the
  // blank's line, hint_heads.h); a field whose hint is no head has none.
  // Keys are not touched. Off, the reference's rule holds alone.
  bool hint_heads = false;
  // A run of check boxes may share a prompt, the text over the run or
  // before its first box, and the nearest such text wins: the label of a
  // box in the row above ("12b [ ] Spouse itemizes on a separate return"
  // over "12d You: [ ] ... [ ] ...") became the prompt of the row under
  // it, and its own box was left with the number of its line. On, the text
  // that starts on a check box's line no farther than a line height after
  // the box is that box's label and is no prompt of a group the box is
  // not among. Off, the reference's rule holds alone.
  bool option_labels = false;
  // A label in the corner of a printed box is set around the blank it
  // names: its first line runs on over the blank and the lines under it
  // stop where the blank begins. The layout takes the long line and the
  // short ones for two blocks, and the blank was keyed by the short ones
  // alone ("by check or money order." for "Amount of estimated tax you
  // are paying by check or money order."). On, the line set right over
  // the key of a blank that runs on over the blank, with nothing between
  // it and the blank, is put before the key (first_lines.h); the program
  // and its optimum are the same either way.
  bool first_lines = false;
  // A numbered line may run on for a paragraph, or end in a list of
  // cases, before its box, and the box was keyed by the last printed line
  // alone ("in the instructions to figure the amount to enter on line
  // 30"). On, a blank with a line's number printed right before it takes
  // the block that begins with that number (numbered_boxes.h); the program
  // and its optimum are the same either way.
  bool numbered_boxes = false;
  // A check box is keyed by the text after it, as a box among options is,
  // and the lone box that ends a numbered line came out as "Check here."
  // although the line says what is checked. On, a check box keyed by the
  // text right after it, alone on its row, with the last line of a
  // numbered block running up to it, takes that block (line_end_boxes.h);
  // the program and its optimum are the same either way.
  bool line_end_boxes = false;
  // The program keeps apart every two candidates that would use one line
  // of text with a row of their own, once for each line they share: on a
  // page with a dozen boxes under one label that was 43,000 rows, and the
  // solver's presolve probed them (fixing each column both ways and
  // following what follows) for seconds before a search that closes at the
  // root. On, the candidates that use one line, no two of them co-owning
  // it, are kept apart by one row, a group that shares a key has one switch
  // for all its lines, a row a line before already gave is not given again,
  // and presolve does not probe. The program allows the same choices and
  // its optimum has the same value; where several choices reach it (boxes
  // in rows under one label, each column as near to it), which one comes
  // back can differ.
  bool compact_program = false;
};

// Chooses the key of every widget value on one page.
//
// `regions` are the page's layout regions, flat and ordered by id, each
// with its text cells; `table_cells` the detected cells of each table
// region; `rules` the boxes of printed rules, read for values in detected
// tables, for AssignOptions::printed_cells and for
// AssignOptions::printed_breaks. Every box is in top-left page
// coordinates. The result's status is "optimal", or the reason free-form
// keying abstained (page over a limit, solver out of time): the page then
// keeps its table keys only.
Assignment assign(std::span<const Widget> widgets, std::span<const Region> regions,
                  const TableCells& table_cells, std::span<const Box> rules,
                  const AssignOptions& options = {});

// The assignment of a page the caller did not read: its widgets' values
// with no key, no candidate and `status` as the reason. Linear in the
// widgets, where assign() over them, regions or not, compares every value
// with every other.
Assignment abstained(std::span<const Widget> widgets, std::string status);

}  // namespace grparse::form_keying
