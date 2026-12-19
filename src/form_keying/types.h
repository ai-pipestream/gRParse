#pragma once

// Data of the geometric AcroForm keying.
//
// One page's widgets, layout regions with their text cells, detected table
// cells and printed rules go in; an Assignment comes out: for every widget
// value its field key, chosen by a small integer program over geometric
// candidates. Every box is in top-left page coordinates (y grows downward).
// Nothing here reads files, keeps state or knows about protobuf.
//
// The keying is held to a reference implementation result for result (NOTICE
// in this directory, tests/form_keying). That fixes the order of every list
// and the arithmetic to the bit: the integer program goes to the same solver
// (HiGHS), and another row or column order can pick another optimum among
// equals.

#include <cmath>
#include <compare>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "form_keying/atom_set.h"

namespace grparse::form_keying {

// How much of a widget a text container or FORM region must cover to hold it.
inline constexpr double kWidgetCoverage = 0.8;
// Field flag bit 17 of a /Btn widget (PDF 32000-1, table 226): a push button.
inline constexpr uint32_t kPushButtonFlag = 1U << 16;

// A box with a top-left origin.
struct Box {
  double l = 0.0;
  double t = 0.0;
  double r = 0.0;
  double b = 0.0;

  double width() const { return r - l; }
  double height() const { return std::fabs(t - b); }
  double area() const { return std::fabs(r - l) * std::fabs(b - t); }
  bool operator==(const Box&) const = default;
};

// The layout labels the keying tells apart; every other label is kOther.
enum class Label {
  kOther,
  kForm,
  kKeyValueRegion,
  kTable,
  kDocumentIndex,
  kPicture,
  kCheckboxSelected,
  kCheckboxUnselected,
  kSectionHeader,
  kPageHeader,
  kPageFooter,
  kTitle,
  kFootnote,
  kText,
  kListItem,
  kCaption,
  kCode,
  kFormula,
};

// One PDF widget annotation with the raw AcroForm state the keying reads.
struct Widget {
  Box box;
  // The field value (/V) as text; empty when the widget has none.
  std::string text;
  // The fully qualified field name; empty when it has none.
  std::string field_name;
  // Field type /Btn: check boxes, radio buttons and push buttons.
  bool button = false;
  // The inherited /Ff mask.
  uint32_t flags = 0;
  // The lettered words printed inside the widget's box, where the caller
  // looked for them: a pattern set in the box itself, such as the MM, DD
  // and YYYY of a date's three boxes. Read by AssignOptions::printed_across
  // alone.
  std::vector<Box> printed;
};

// One text cell (a text line) of a layout region.
struct TextCell {
  int index = 0;
  std::string text;
  Box box;
};

// One layout region with the text cells the layout assigned to it. Regions
// are passed flat (children beside their parents) and ordered by id.
struct Region {
  int id = 0;
  Label label = Label::kOther;
  Box box;
  std::vector<TextCell> cells;
  // The region this one is a child of (a block inside a form region or a
  // table); nullopt for a region of the page itself. Read by plan() only.
  std::optional<int> parent;
};

// One detected cell of a table region.
struct TableCell {
  std::optional<Box> box;
  int start_row = 0;
  int end_row = 0;
  int start_col = 0;
  int end_col = 0;
  std::string text;
};

// The detected cells of each table region, by region id.
using TableCells = std::map<int, std::vector<TableCell>>;

// The detected table, and its cell, that a box belongs to.
struct Scope {
  std::optional<int> table;
  std::optional<int> cell;

  bool eligible() const { return !table.has_value() || cell.has_value(); }
  auto operator<=>(const Scope&) const = default;
};

struct Value {
  // Position of the widget in the list passed to assign().
  int widget = 0;
  Box box;
  Scope scope;
  bool checkbox = false;
  std::string text;
  std::string field_name;
  // Widget::printed.
  std::vector<Box> printed;
};

// Printed text considered as a field key or hint.
struct KeyText {
  std::string text;
  Box box;
  AtomSet atoms;
  Scope scope;
  // Layout label of the source block; nullopt for table cells.
  std::optional<Label> label;
  bool fragment = false;
  // Joined from adjacent layout blocks.
  bool stack = false;
};

enum class Side { kInside, kUp, kDown, kLeft, kRight };
std::string_view side_name(Side side);

enum class Kind {
  kFieldKey,
  kOptionKey,
  kCompositeField,
  kInlineClause,
  kChoiceGroup,
  kTableCell,
};
std::string_view kind_name(Kind kind);

// A candidate's named cost terms, in the order they were first set: the
// cost is their sum in that order, compensated the way CPython's sum() is.
class Features {
 public:
  void set(std::string_view name, double value);
  // The term's value; 0 when it was never set.
  double get(std::string_view name) const;
  double cost() const;
  const std::vector<std::pair<std::string_view, double>>& terms() const { return terms_; }

 private:
  std::vector<std::pair<std::string_view, double>> terms_;
};

struct Candidate {
  // Positions in the value list, not y order.
  std::vector<int> members;
  // Index into Assignment::key_texts.
  int key = 0;
  Kind kind = Kind::kFieldKey;
  Features features;
  // For single-value keys: where the key faces it.
  std::optional<Side> side;
  // Index of extra context, e.g. a column header.
  std::optional<int> hint;

  double cost() const { return features.cost(); }
};

// The grid cell of a detected table that a value sits in.
struct TableSlot {
  int table = 0;
  std::pair<int, int> rows;
  std::pair<int, int> columns;
  // Index of lettered key text in the same cell, if any.
  std::optional<int> key;
  bool operator==(const TableSlot&) const = default;
};

using CellRef = std::pair<int, int>;  // (region id, cell index)

// One page's keying inputs.
struct Inputs {
  std::vector<Value> values;
  std::vector<KeyText> key_texts;
  // Median height of the page's text lines.
  double h = 1.0;
  // Text atom -> the cells it was read from.
  std::map<int, std::set<CellRef>> sources;
  // Source cells recognized as painted widget values.
  std::set<CellRef> painted_cells;
};

// The integer program of one page, rows and columns in construction order.
struct Program {
  std::vector<double> costs;
  std::vector<std::vector<std::pair<int, double>>> rows;
  std::vector<double> lower;
  std::vector<double> upper;
};

struct Assignment {
  std::vector<Value> values;
  std::vector<KeyText> key_texts;
  std::vector<Candidate> candidates;
  // Indices into `candidates`.
  std::vector<int> selected;
  // "optimal", or why free-form keying abstained on this page.
  std::string status;
  // Median height of the page's text lines, the unit of every distance.
  double h = 1.0;
  std::map<int, TableSlot> slots;
  std::map<int, std::set<CellRef>> sources;
  std::set<CellRef> painted_cells;
  // The program that was solved; empty when the page needed none.
  Program program;
};

}  // namespace grparse::form_keying
