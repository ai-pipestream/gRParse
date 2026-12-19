#include "form_keying/inputs.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <unordered_map>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// Layout regions whose cells never become keys.
bool never_keys(Label label) {
  return label == Label::kForm || label == Label::kKeyValueRegion || label == Label::kTable ||
         label == Label::kDocumentIndex || label == Label::kPicture;
}

// The filled values the page's widgets paint into it, by their text.
class PaintedValues {
 public:
  explicit PaintedValues(const std::vector<Value>& values) {
    for (const Value& v : values) boxes_[without_whitespace(v.text)].push_back(v.box);
  }
  // Whether the text is such a value: it sits inside the widget's box and
  // equals the widget's value.
  bool contain(const Box& box, std::string_view text) const {
    const auto found = boxes_.find(without_whitespace(text));
    return found != boxes_.end() &&
           std::ranges::any_of(found->second, [&](const Box& v) { return contains(v, box); });
  }

 private:
  std::unordered_map<std::string, std::vector<Box>> boxes_;
};

// The key texts by (atoms, scope), in first-insertion
// order; a later insert under the same key replaces the value in place.
class KeyTextIndex {
 public:
  void assign(KeyText key_text) {
    const auto [found, inserted] = positions_.try_emplace(key_of(key_text), items_.size());
    if (inserted) {
      items_.push_back(std::move(key_text));
    } else {
      items_[found->second] = std::move(key_text);
    }
  }
  void set_default(KeyText key_text) {
    if (positions_.try_emplace(key_of(key_text), items_.size()).second) {
      items_.push_back(std::move(key_text));
    }
  }
  std::vector<KeyText>& items() { return items_; }

 private:
  using Key = std::pair<std::vector<int>, Scope>;
  static Key key_of(const KeyText& key_text) {
    return {key_text.atoms.sorted(), key_text.scope};
  }
  std::map<Key, size_t> positions_;
  std::vector<KeyText> items_;
};

// statistics.median
double median(std::vector<double> data) {
  std::sort(data.begin(), data.end());
  const size_t n = data.size();
  if (n % 2 == 1) return data[n / 2];
  return (data[n / 2 - 1] + data[n / 2]) / 2;
}

struct AtomCell {
  int atom;
  std::string text;
  Box box;
};

KeyText joined(std::span<const KeyText* const> parts) {
  KeyText key_text;
  std::vector<Box> boxes;
  std::vector<const AtomSet*> atoms;
  for (const KeyText* part : parts) {
    if (!key_text.text.empty() || part != parts.front()) key_text.text += ' ';
    key_text.text += part->text;
    boxes.push_back(part->box);
    atoms.push_back(&part->atoms);
  }
  key_text.box = enclosing(boxes);
  key_text.atoms = AtomSet::joined(atoms);
  key_text.scope = parts.front()->scope;
  key_text.label = parts.front()->label;
  key_text.stack = true;
  return key_text;
}

bool heading_or_furniture(const std::optional<Label>& label) {
  return label == Label::kSectionHeader || label == Label::kPageHeader ||
         label == Label::kPageFooter || label == Label::kTitle;
}

// Whether a box that shares `overlap` of its `extent` with a table along
// one axis reaches into the table there: by more than `edge`, or with all
// of itself (a box thinner than the edge that lies inside).
bool reaches(double overlap, double extent, double edge) {
  return overlap > edge || (edge > 0 && overlap > 0 && overlap >= extent);
}

}  // namespace

bool is_skipped(const Widget& widget) {
  if (widget.box.width() <= 0 || widget.box.height() <= 0) return true;
  return widget.button && (widget.flags & kPushButtonFlag) != 0;
}

std::vector<const Region*> table_regions(std::span<const Region> regions) {
  std::vector<const Region*> tables;
  for (const Region& region : regions) {
    if (region.label == Label::kTable || region.label == Label::kDocumentIndex) {
      tables.push_back(&region);
    }
  }
  return tables;
}

Scope scope_in(const Box& box, std::span<const Region* const> all_tables,
               const TableCells& table_cells, double edge) {
  // min over (area, id) of the table regions the box touches.
  const Region* table = nullptr;
  std::vector<const Region*> tables;
  for (const Region* candidate : all_tables) {
    const Region& region = *candidate;
    if (!(reaches(x_overlap(region.box, box), box.width(), edge) &&
          reaches(y_overlap(region.box, box), box.height(), edge))) {
      continue;
    }
    tables.push_back(&region);
    if (table == nullptr || std::pair(region.box.area(), region.id) <
                                std::pair(table->box.area(), table->id)) {
      table = &region;
    }
  }
  if (table == nullptr) return {};
  // Any intersection excludes a box from the outside pool. A local exception
  // requires complete containment in one unambiguous detected cell.
  if (!contains(table->box, box) ||
      std::ranges::any_of(tables, [&](const Region* other) {
        return other->id != table->id && !contains(other->box, table->box);
      })) {
    return {table->id, std::nullopt};
  }
  std::optional<int> only;
  int count = 0;
  if (const auto found = table_cells.find(table->id); found != table_cells.end()) {
    for (size_t i = 0; i < found->second.size(); ++i) {
      const TableCell& cell = found->second[i];
      if (cell.box.has_value() && contains(*cell.box, box)) {
        if (count == 0) only = static_cast<int>(i);
        ++count;
      }
    }
  }
  return {table->id, count == 1 ? only : std::nullopt};
}

Inputs read_inputs(std::span<const Widget> widgets, std::span<const Region> regions,
                   const TableCells& table_cells, std::span<const Rule> breaks, double edge) {
  Inputs read;
  // A page has few tables and many cells: every scope is looked up among
  // the tables alone.
  const std::vector<const Region*> tables = table_regions(regions);
  for (size_t i = 0; i < widgets.size(); ++i) {
    const Widget& native = widgets[i];
    if (is_skipped(native)) continue;
    read.values.push_back({static_cast<int>(i), native.box,
                           scope_in(native.box, tables, table_cells, edge), native.button,
                           native.text, native.field_name, native.printed});
  }

  const PaintedValues painted(read.values);

  // Atom identity is source-backed and shared by all overlapping span choices.
  std::map<std::tuple<int, std::array<double, 4>, std::string>, int> atoms;
  KeyTextIndex key_texts;
  std::vector<double> heights;
  for (const Region& region : regions) {
    if (never_keys(region.label)) continue;
    // Scopes in first-seen order.
    std::vector<std::pair<Scope, std::vector<AtomCell>>> by_scope;
    for (const TextCell& cell : region.cells) {
      const std::string_view text = strip(cell.text);
      if (text.empty()) continue;
      const CellRef ref{region.id, cell.index};
      // Cleanup also reads cells excluded by candidate area or table scope.
      if (painted.contain(cell.box, text)) read.painted_cells.insert(ref);
      if (cell.box.area() <= 0 || read.painted_cells.contains(ref)) continue;
      const Scope scope = scope_in(cell.box, tables, table_cells);
      if (!scope.eligible()) continue;
      const int atom = atoms
                           .try_emplace({cell.index,
                                         {cell.box.l, cell.box.t, cell.box.r, cell.box.b},
                                         std::string(text)},
                                        static_cast<int>(atoms.size()))
                           .first->second;
      read.sources[atom].insert(ref);
      heights.push_back(cell.box.height());
      auto found = std::ranges::find(by_scope, scope, [](const auto& e) { return e.first; });
      if (found == by_scope.end()) {
        by_scope.emplace_back(scope, std::vector<AtomCell>{});
        found = std::prev(by_scope.end());
      }
      found->second.push_back({atom, std::string(text), cell.box});
    }
    for (const auto& [scope, cells] : by_scope) {
      // The whole block, then each of its cells.
      for (size_t pick = 0; pick <= cells.size(); ++pick) {
        const std::span<const AtomCell> bundle =
            pick == 0 ? std::span(cells) : std::span(cells).subspan(pick - 1, 1);
        std::vector<int> ids;
        std::vector<Box> boxes;
        std::string text;
        for (const AtomCell& cell : bundle) {
          ids.push_back(cell.atom);
          boxes.push_back(cell.box);
          if (&cell != &bundle.front()) text += ' ';
          text += cell.text;
        }
        const Box box = enclosing(boxes);
        if (scope_in(box, tables, table_cells) != scope) continue;
        key_texts.assign({std::move(text), box, AtomSet::of(ids), scope, region.label,
                          bundle.size() < cells.size(), false});
      }
    }
  }
  read.h = heights.empty() ? 1.0 : median(std::move(heights));
  if (key_texts.items().size() > kMaxKeyTexts) {
    // Joining keys compares every pair of blocks; a page this large
    // abstains in assign() anyway.
    read.key_texts = std::move(key_texts.items());
    return read;
  }
  // Rebuild whole keys the layout split into pieces: first the pieces of one
  // text line, then the lines of one key. Joined keys compete with their
  // pieces; they never replace them.
  std::vector<KeyText> whole;
  for (const KeyText& key_text : key_texts.items()) {
    if (!key_text.fragment) whole.push_back(key_text);
  }
  const std::vector<KeyText> blocks = join_lines(whole, read.values, read.h);
  const std::vector<KeyText> stacked = join_stacks(blocks, read.values, read.h, breaks);
  for (const KeyText& key_text : blocks) key_texts.set_default(key_text);
  for (const KeyText& key_text : stacked) key_texts.set_default(key_text);
  read.key_texts = std::move(key_texts.items());
  return read;
}

std::vector<KeyText> join_lines(const std::vector<KeyText>& blocks,
                                const std::vector<Value>& values, double h) {
  const size_t n = blocks.size();
  // The values each block sits directly above or below.
  std::vector<std::vector<int>> below(n);
  // The blocks on the lines just above and below each block.
  std::vector<std::vector<int>> neighbours(n);
  for (size_t i = 0; i < n; ++i) {
    const KeyText& b = blocks[i];
    for (size_t v = 0; v < values.size(); ++v) {
      if (values[v].scope == b.scope &&
          x_overlap(b.box, values[v].box) >=
              0.5 * std::min(b.box.width(), values[v].box.width()) &&
          gap(b.box, values[v].box) <= h) {
        below[i].push_back(static_cast<int>(v));
      }
    }
    for (size_t k = 0; k < n; ++k) {
      const KeyText& other = blocks[k];
      if (other.scope != b.scope || !(x_overlap(b.box, other.box) > 0)) continue;
      const double apart = std::max(other.box.t - b.box.b, b.box.t - other.box.b);
      if (0 < apart && apart <= 0.75 * h) neighbours[i].push_back(static_cast<int>(k));
    }
  }
  // Each block's nearest neighbour to the right on its line.
  std::vector<int> nearest(n, -1);
  for (size_t i = 0; i < n; ++i) {
    const Box& a = blocks[i].box;
    for (size_t j = 0; j < n; ++j) {
      const Box& b = blocks[j].box;
      if (j == i || blocks[j].scope != blocks[i].scope ||
          !(std::min(a.height(), b.height()) >= 0.8 * std::max(a.height(), b.height())) ||
          !(y_overlap(a, b) >= 0.8 * std::min(a.height(), b.height())) ||
          !(-0.25 * h <= b.l - a.r && b.l - a.r <= h)) {
        continue;
      }
      if (nearest[i] < 0 || b.l < blocks[nearest[i]].box.l) nearest[i] = static_cast<int>(j);
    }
  }
  const auto nested = [](const std::vector<int>& x, const std::vector<int>& y) {
    return std::ranges::includes(y, x) || std::ranges::includes(x, y);
  };
  std::vector<int> links(n, -1);
  std::vector<bool> linked_to(n, false);
  for (size_t i = 0; i < n; ++i) {
    const int j = nearest[i];
    if (j < 0) continue;
    const Box& a = blocks[i].box;
    const Box& b = blocks[j].box;
    const Box between{std::min(a.r, b.l), std::max(a.t, b.t), std::max(a.r, b.l),
                      std::min(a.b, b.b)};
    // Mutual: no other block has j as its nearest.
    const bool only = std::ranges::count(nearest, j) == 1;
    if (only && nested(below[i], below[j]) && neighbours[i] == neighbours[j] &&
        std::ranges::none_of(values, [&](const Value& v) {
          return intersection_area(v.box, between) > 0;
        })) {
      links[i] = j;
      linked_to[j] = true;
    }
  }
  std::vector<KeyText> result;
  for (size_t start = 0; start < n; ++start) {
    if (linked_to[start]) continue;
    std::vector<const KeyText*> run{&blocks[start]};
    for (int at = links[start]; at >= 0 && run.size() <= n; at = links[at]) {
      run.push_back(&blocks[at]);
    }
    result.push_back(run.size() == 1 ? blocks[start] : joined(run));
  }
  return result;
}

std::vector<KeyText> join_stacks(const std::vector<KeyText>& blocks,
                                 const std::vector<Value>& values, double h,
                                 std::span<const Rule> breaks) {
  std::vector<const KeyText*> joinable;
  for (const KeyText& b : blocks) {
    if (lettered(b.text) && b.box.height() <= 1.5 * h && !heading_or_furniture(b.label) &&
        std::ranges::none_of(values, [&](const Value& v) {
          return intersection_area(b.box, v.box) > 0 &&
                 y_overlap(b.box, v.box) >= 0.5 * std::min(b.box.height(), v.box.height());
        })) {
      joinable.push_back(&b);
    }
  }
  const auto adjacent = [h](const Box& upper, const Box& lower) {
    return lower.t > upper.t && -0.25 * h <= lower.t - upper.b && lower.t - upper.b <= 0.75 * h &&
           x_overlap(upper, lower) >= 0.5 * std::min(upper.width(), lower.width()) &&
           std::min(upper.height(), lower.height()) >=
               0.95 * std::max(upper.height(), lower.height());
  };
  // A rule between the middles of the two lines that runs past both ends
  // of both.
  const auto parted = [&](const Box& upper, const Box& lower) {
    return std::ranges::any_of(breaks, [&](const Rule& rule) {
      return rule.horizontal && rule.at > 0.5 * (upper.t + upper.b) &&
             rule.at < 0.5 * (lower.t + lower.b) &&
             rule.start <= std::min(upper.l, lower.l) + kSameLine &&
             rule.end >= std::max(upper.r, lower.r) - kSameLine;
    });
  };
  const size_t n = joinable.size();
  // The values on each block's row.
  std::vector<std::vector<int>> rows(n);
  for (size_t i = 0; i < n; ++i) {
    const KeyText& b = *joinable[i];
    for (size_t v = 0; v < values.size(); ++v) {
      if (values[v].scope == b.scope &&
          y_overlap(b.box, values[v].box) >=
              0.5 * std::min(b.box.height(), values[v].box.height())) {
        rows[i].push_back(static_cast<int>(v));
      }
    }
  }
  std::vector<int> below(n, -1);
  for (size_t i = 0; i < n; ++i) {
    const KeyText& upper = *joinable[i];
    int j = -1;
    int under = 0;
    for (size_t k = 0; k < n; ++k) {
      if (joinable[k]->scope == upper.scope && adjacent(upper.box, joinable[k]->box)) {
        if (under == 0) j = static_cast<int>(k);
        ++under;
      }
    }
    if (under != 1) continue;
    const Box& u = upper.box;
    const Box& lower = joinable[j]->box;
    // The blocks directly over the lower one must be this one alone.
    bool alone = true;
    int over = 0;
    for (size_t k = 0; k < n; ++k) {
      if (joinable[k]->scope == upper.scope && adjacent(joinable[k]->box, lower)) {
        ++over;
        if (k != i) alone = false;
      }
    }
    if (over == 1 && alone && !parted(u, lower) &&
        (std::fabs(lower.l - u.l) <= h || std::fabs(lower.l + lower.r - u.l - u.r) <= 2 * h) &&
        std::ranges::includes(rows[j], rows[i])) {
      below[i] = j;
    }
  }
  std::vector<KeyText> keys;
  for (size_t start = 0; start < n; ++start) {
    std::vector<const KeyText*> chain{joinable[start]};
    int index = static_cast<int>(start);
    while (below[index] >= 0 && chain.size() < 4) {
      index = below[index];
      chain.push_back(joinable[index]);
      keys.push_back(joined(chain));
    }
  }
  return keys;
}

}  // namespace grparse::form_keying
