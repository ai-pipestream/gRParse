#include "renderer_base.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <simdutf.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/arena_ref.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse::render {

ArenaRef parse_ref(const std::string& ref) {
  static const std::vector<std::pair<std::string, ArenaRef::Kind>> kArenas{
      {"#/texts/", ArenaRef::kText},
      {"#/tables/", ArenaRef::kTable},
      {"#/pictures/", ArenaRef::kPicture},
      {"#/groups/", ArenaRef::kGroup},
      {"#/key_value_items/", ArenaRef::kKeyValue},
      {"#/form_items/", ArenaRef::kForm},
      {"#/field_regions/", ArenaRef::kFieldRegion},
      {"#/field_items/", ArenaRef::kFieldItem},
      {"#/tracks/", ArenaRef::kTrack},
  };
  for (const auto& [prefix, kind] : kArenas) {
    if (!ref.starts_with(prefix)) continue;
    // Preserve the renderer's existing 9-digit contract: a 10-digit ref
    // resolves to kUnknown even when it fits in int.
    if (ref.size() - prefix.size() > 9) return {};
    const auto index = arena_index(ref, prefix);
    return index.has_value() ? ArenaRef{kind, *index} : ArenaRef{};
  }
  return {};
}

const docv1::TextItemBase* text_base(const docv1::BaseTextItem& item) {
  switch (item.item_case()) {
    case docv1::BaseTextItem::kTitle: return &item.title().base();
    case docv1::BaseTextItem::kSectionHeader: return &item.section_header().base();
    case docv1::BaseTextItem::kListItem: return &item.list_item().base();
    case docv1::BaseTextItem::kFormula: return &item.formula().base();
    case docv1::BaseTextItem::kText: return &item.text().base();
    case docv1::BaseTextItem::kFieldHeading: return &item.field_heading().base();
    case docv1::BaseTextItem::kFieldValue: return &item.field_value().base();
    case docv1::BaseTextItem::kCode:
    case docv1::BaseTextItem::ITEM_NOT_SET: return nullptr;
  }
  return nullptr;
}

std::optional<int> printed_number(const docv1::BaseTextItem& item) {
  if (item.item_case() != docv1::BaseTextItem::kListItem || !item.list_item().enumerated()) return std::nullopt;
  const std::string& marker = item.list_item().marker();
  int number = 0;
  const char* end = marker.data() + marker.size();
  const auto [after, error] = std::from_chars(marker.data(), end, number);
  if (error != std::errc() || number < 0 || number > 999'999'999 || after + 1 != end || *after != '.') return std::nullopt;
  return number;
}

int heading_rank(int level) {
  return std::min(std::max(level, 1) + 1, 6);
}

std::string trimmed(const std::string& text) {
  const auto begin = text.find_first_not_of(" \t\r\n\f\v");
  if (begin == std::string::npos) return std::string();
  const auto end = text.find_last_not_of(" \t\r\n\f\v");
  return text.substr(begin, end - begin + 1);
}

std::string code_fence_language(const docv1::CodeItem& code) {
  if (code.has_code_language_raw()) return code.code_language_raw();
  switch (code.code_language()) {
    case docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED:
    case docv1::CODE_LANGUAGE_LABEL_UNKNOWN:
      return std::string();
    case docv1::CODE_LANGUAGE_LABEL_C_PLUS_PLUS: return "cpp";
    case docv1::CODE_LANGUAGE_LABEL_C_SHARP: return "csharp";
    default: break;
  }
  std::string name = docv1::CodeLanguageLabel_Name(code.code_language());
  static const std::string kPrefix = "CODE_LANGUAGE_LABEL_";
  if (name.starts_with(kPrefix)) name = name.substr(kPrefix.size());
  std::ranges::transform(name, name.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return name;
}

std::string code_export_language(const docv1::CodeItem& code) {
  std::string raw;
  if (code.has_code_language_raw()) {
    raw = code.code_language_raw();
  } else if (code.code_language() == docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED ||
             code.code_language() == docv1::CODE_LANGUAGE_LABEL_UNKNOWN) {
    return std::string();
  } else if (const auto canonical = code_language_string(code.code_language())) {
    raw.assign(*canonical);
  } else {
    return std::string();
  }
  std::ranges::transform(raw, raw.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return raw == "unknown" ? std::string() : raw;
}

GridBudget::Table* GridBudget::listed(const docv1::TableData& data, int rows, int cols) {
  // A table's notes arrive together while its grid is built, so its entry
  // is almost always the last one.
  for (auto entry = tables_.rbegin(); entry != tables_.rend(); ++entry) {
    if (entry->data == &data) return &*entry;
  }
  if (tables_.size() >= kMaximumListedTables) return nullptr;
  tables_.push_back({&data, rows, cols, rows, cols, 0});
  return &tables_.back();
}

void GridBudget::note_cut(const docv1::TableData& data, int rows, int cols, int kept_rows,
                          int kept_cols) {
  ++tables_cut_;
  rows_dropped_ += rows - kept_rows;
  columns_dropped_ += cols - kept_cols;
  if (Table* table = listed(data, rows, cols)) {
    table->kept_rows = kept_rows;
    table->kept_cols = kept_cols;
  }
}

void GridBudget::note_span_not_repeated(const docv1::TableData& data, int rows, int cols) {
  ++spans_not_repeated_;
  if (Table* table = listed(data, rows, cols)) ++table->spans_not_repeated;
}

void report_omissions(const GridBudget& budget, const docv1::Document& document,
                      parsev1::RenderOmissions* out) {
  if (out == nullptr || (budget.tables_cut() == 0 && budget.spans_not_repeated() == 0)) return;
  out->set_tables_cut(budget.tables_cut());
  out->set_rows_dropped(budget.rows_dropped());
  out->set_columns_dropped(budget.columns_dropped());
  out->set_spans_not_repeated(budget.spans_not_repeated());
  // The grids were built from table data alone; the item each one belongs
  // to is found by where that data lives in the document.
  std::unordered_map<const docv1::TableData*, const std::string*> owners;
  for (const auto& table : document.tables()) {
    if (table.has_data()) owners.emplace(&table.data(), &table.self_ref());
  }
  for (const auto& picture : document.pictures()) {
    if (picture.has_meta() && picture.meta().has_tabular_chart() &&
        picture.meta().tabular_chart().has_chart_data()) {
      owners.emplace(&picture.meta().tabular_chart().chart_data(), &picture.self_ref());
    }
    for (const auto& annotation : picture.annotations()) {
      if (annotation.has_tabular_chart() && annotation.tabular_chart().has_chart_data()) {
        owners.emplace(&annotation.tabular_chart().chart_data(), &picture.self_ref());
      }
    }
  }
  for (const GridBudget::Table& table : budget.tables()) {
    auto* entry = out->add_tables();
    if (const auto owner = owners.find(table.data); owner != owners.end()) {
      entry->set_item_ref(*owner->second);
    }
    entry->set_declared_rows(table.declared_rows);
    entry->set_declared_cols(table.declared_cols);
    entry->set_kept_rows(table.kept_rows);
    entry->set_kept_cols(table.kept_cols);
    entry->set_spans_not_repeated(table.spans_not_repeated);
  }
}

namespace {

// The most positions a dense grid may hold (32 MiB of pointers). Table
// dimensions are untrusted: a sheet whose used range ends at XFD1048576
// declares 1,048,576 x 16,384, a grid of about 137 GB. Above the budget the
// grid keeps its leading rows and columns and drops the rest, with a warning.
constexpr std::int64_t kMaxGridPositions = std::int64_t{1} << 22;

// The grid rows and columns kept for `data`, a declared rows x cols table,
// spent from the document's budget. A cut goes on the budget's account as
// well as to stderr: the log line is for the operator and is written once
// per document, the account is what the caller is told and covers every
// table.
std::pair<int, int> kept_dimensions(const docv1::TableData& data, int rows, int cols,
                                    GridBudget& budget) {
  const std::int64_t allowance = std::min(kMaxGridPositions, budget.remaining());
  if (static_cast<std::int64_t>(rows) * cols <= allowance) {
    budget.spend(static_cast<std::int64_t>(rows) * cols);
    return {rows, cols};
  }
  const int kept_cols = static_cast<int>(std::min<std::int64_t>(cols, allowance));
  const int kept_rows = kept_cols == 0 ? 0 : static_cast<int>(allowance / kept_cols);
  if (budget.first_truncation()) {
    std::println(stderr,
                 "grparse: table of {} x {} positions exceeds the render budget of {} "
                 "({} left for the document); rendering the first {} x {}, and later "
                 "truncations in this document are not logged",
                 rows, cols, kMaxGridPositions, budget.remaining(), kept_rows, kept_cols);
  }
  budget.note_cut(data, rows, cols, kept_rows, kept_cols);
  budget.spend(static_cast<std::int64_t>(kept_rows) * kept_cols);
  return {kept_rows, kept_cols};
}

// The kept indexes an offset range reaches along one grid dimension, as
// two half-open spans in visiting order: `wrapped` holds the positions
// negative offsets reach (counted back from the declared size), `direct`
// the rest.
struct Reach {
  std::pair<int, int> wrapped{0, 0};
  std::pair<int, int> direct{0, 0};

  std::int64_t count() const {
    return std::max(0, wrapped.second - wrapped.first) +
           std::max(0, direct.second - direct.first);
  }
  int first() const { return wrapped.first < wrapped.second ? wrapped.first : direct.first; }
  template <typename Visit>
  void each(const Visit& visit) const {
    for (int index = wrapped.first; index < wrapped.second; ++index) visit(index);
    for (int index = direct.first; index < direct.second; ++index) visit(index);
  }
};

// Writes `cell` at every position its row and column reaches cover, or,
// when the document's budget cannot pay for the repeats, at the first one
// only: the cell's text then appears once instead of once per position,
// which the budget records against `data`, the cell's table.
void place_cell(std::vector<std::vector<const docv1::TableCell*>>& grid,
                const docv1::TableData& data, const docv1::TableCell& cell, const Reach& rows,
                const Reach& cols, GridBudget& budget) {
  const std::int64_t covered = rows.count() * cols.count();
  if (covered == 0) return;
  if (!budget.spend_repeats(covered - 1, static_cast<std::int64_t>(cell.text().size()))) {
    if (budget.first_truncation()) {
      std::println(stderr,
                   "grparse: a table cell spanning {} positions exceeds the document's "
                   "span budget; it renders at its first position only, and later "
                   "truncations in this document are not logged",
                   covered);
    }
    budget.note_span_not_repeated(data, static_cast<int>(grid.size()),
                                  static_cast<int>(grid.front().size()));
    grid[static_cast<std::size_t>(rows.first())][static_cast<std::size_t>(cols.first())] = &cell;
    return;
  }
  rows.each([&](int row) {
    cols.each([&](int col) {
      grid[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)] = &cell;
    });
  });
}

}  // namespace

std::vector<std::vector<const docv1::TableCell*>> table_grid(
    const docv1::TableData& data, GridBudget& budget) {
  std::vector<std::vector<const docv1::TableCell*>> grid;
  if (!data.grid().empty()) {
    // A collector's grid may be jagged, and the renderers pad every row to
    // the widest, so the rows times the widest row is what it costs.
    int widest = 0;
    for (const auto& row : data.grid()) widest = std::max(widest, row.cells_size());
    const auto [rows, cols] = kept_dimensions(data, data.grid_size(), widest, budget);
    grid.reserve(static_cast<size_t>(rows));
    for (const auto& row : data.grid()) {
      if (static_cast<int>(grid.size()) == rows) break;
      std::vector<const docv1::TableCell*> cells;
      const int kept = std::min(row.cells_size(), cols);
      cells.reserve(static_cast<size_t>(kept));
      for (int index = 0; index < kept; ++index) cells.push_back(&row.cells(index));
      grid.push_back(std::move(cells));
    }
    return grid;
  }
  if (data.num_rows() <= 0 || data.num_cols() <= 0) return grid;
  const auto [rows, cols] =
      kept_dimensions(data, data.num_rows(), data.num_cols(), budget);
  grid.assign(static_cast<size_t>(rows),
              std::vector<const docv1::TableCell*>(static_cast<size_t>(cols), nullptr));
  for (const auto& cell : data.table_cells()) {
    const int row_end = std::min(
        rows, std::max(cell.end_row_offset_idx(), cell.start_row_offset_idx() + 1));
    const int col_end = std::min(
        cols, std::max(cell.end_col_offset_idx(), cell.start_col_offset_idx() + 1));
    Reach row_reach;
    row_reach.direct = {std::max(0, cell.start_row_offset_idx()), row_end};
    Reach col_reach;
    col_reach.direct = {std::max(0, cell.start_col_offset_idx()), col_end};
    place_cell(grid, data, cell, row_reach, col_reach, budget);
  }
  return grid;
}

std::vector<std::vector<const docv1::TableCell*>> derived_table_grid(
    const docv1::TableData& data, GridBudget& budget) {
  const int rows = std::max(data.num_rows(), 0);
  const int cols = std::max(data.num_cols(), 0);
  const auto [kept_rows, kept_cols] = kept_dimensions(data, rows, cols, budget);
  std::vector<std::vector<const docv1::TableCell*>> grid(
      static_cast<std::size_t>(kept_rows),
      std::vector<const docv1::TableCell*>(static_cast<std::size_t>(kept_cols), nullptr));
  // The kept positions an offset range [begin, end) reaches: a negative
  // offset counts back from the declared size, and one that falls off the
  // front reaches nothing.
  const auto reach = [](int begin, int end, int size, int kept) {
    end = std::min(end, size);
    begin = std::min(begin, size);
    Reach out;
    const int wrapped_begin = std::max(begin, -size);
    const int wrapped_end = std::min({end, 0, kept - size});
    if (wrapped_begin < wrapped_end) out.wrapped = {wrapped_begin + size, wrapped_end + size};
    out.direct = {std::max(begin, 0), std::min(end, kept)};
    return out;
  };
  for (const auto& cell : data.table_cells()) {
    place_cell(grid, data, cell,
               reach(cell.start_row_offset_idx(), cell.end_row_offset_idx(), rows, kept_rows),
               reach(cell.start_col_offset_idx(), cell.end_col_offset_idx(), cols, kept_cols),
               budget);
  }
  return grid;
}

namespace {

bool is_special_scheme(std::string_view scheme) {
  return scheme == "http" || scheme == "https" || scheme == "ws" ||
         scheme == "wss" || scheme == "ftp" || scheme == "file";
}

}  // namespace

bool is_safe_hyperlink(std::string_view uri) {
  std::string cleaned;
  cleaned.reserve(uri.size());
  for (const char c : uri) {
    if (c == '\t' || c == '\r' || c == '\n') continue;
    if (cleaned.empty() && static_cast<unsigned char>(c) <= 0x20) continue;
    cleaned.push_back(c);
  }
  if (cleaned.empty() || std::isalpha(static_cast<unsigned char>(cleaned.front())) == 0) {
    return true;
  }
  std::size_t end = 1;
  while (end < cleaned.size()) {
    const auto c = static_cast<unsigned char>(cleaned[end]);
    if (std::isalnum(c) == 0 && c != '+' && c != '.' && c != '-') break;
    ++end;
  }
  if (end >= cleaned.size() || cleaned[end] != ':') return true;
  if (end == 1) return true;
  std::string scheme = cleaned.substr(0, end);
  for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  static constexpr std::string_view kSafe[] = {"http", "https", "ftp",  "ftps",
                                               "sftp", "mailto", "tel", "file"};
  return std::ranges::find(kSafe, scheme) != std::end(kSafe);
}

std::string markdown_link_destination(std::string_view uri) {
  const auto word = [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c >= 0x80;
  };
  std::string out;
  out.reserve(uri.size());
  for (std::size_t i = 0; i < uri.size(); ++i) {
    const auto c = static_cast<unsigned char>(uri[i]);
    if (c == '&') {
      std::size_t j = i + 1;
      if (j < uri.size() && uri[j] == '#') ++j;
      const std::size_t name = j;
      while (j < uri.size() && word(static_cast<unsigned char>(uri[j]))) ++j;
      if (j > name && j < uri.size() && uri[j] == ';') {
        out.append("&amp;");
        continue;
      }
      out.push_back('&');
      continue;
    }
    if (c <= 0x20 || c == 0x7f || c == '(' || c == ')' || c == '<' || c == '>' ||
        c == '"' || c == '\\') {
      static constexpr char kHex[] = "0123456789ABCDEF";
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0xF]);
      continue;
    }
    out.push_back(static_cast<char>(c));
  }
  return out;
}

std::string normalized_uri(const std::string& uri) {
  // Scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"
  std::size_t colon = std::string::npos;
  if (!uri.empty() && std::isalpha(static_cast<unsigned char>(uri[0]))) {
    for (std::size_t i = 1; i < uri.size(); ++i) {
      const char c = uri[i];
      if (c == ':') {
        colon = i;
        break;
      }
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' &&
          c != '.') {
        break;
      }
    }
  }
  if (colon == std::string::npos) return uri;

  std::string scheme = uri.substr(0, colon);
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  std::string rest = uri.substr(colon + 1);
  if (!is_special_scheme(scheme) || !rest.starts_with("//")) {
    return scheme + ":" + rest;
  }

  const std::size_t authority_start = 2;
  std::size_t authority_end = rest.find_first_of("/?#", authority_start);
  if (authority_end == std::string::npos) authority_end = rest.size();
  std::string authority =
      rest.substr(authority_start, authority_end - authority_start);
  // Lowercase the host: the part after any userinfo and before any port.
  const std::size_t host_start =
      authority.rfind('@') == std::string::npos ? 0 : authority.rfind('@') + 1;
  std::size_t host_end = authority.find(':', host_start);
  if (host_end == std::string::npos) host_end = authority.size();
  std::transform(authority.begin() + static_cast<std::ptrdiff_t>(host_start),
                 authority.begin() + static_cast<std::ptrdiff_t>(host_end),
                 authority.begin() + static_cast<std::ptrdiff_t>(host_start),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  std::string tail = rest.substr(authority_end);
  if (tail.empty() || tail[0] == '?' || tail[0] == '#') tail.insert(0, "/");
  return scheme + "://" + authority + tail;
}

namespace {

// The canonical spelling of every tag the vocabulary names. A tag the table
// does not list (unset, unspecified, or one this build does not know) has no
// canonical spelling and reports none.
struct CodeLanguageName {
  docv1::CodeLanguageLabel tag;
  std::string_view name;
};

constexpr CodeLanguageName kCodeLanguageNames[] = {
    {docv1::CODE_LANGUAGE_LABEL_ADA, "Ada"},
    {docv1::CODE_LANGUAGE_LABEL_AWK, "Awk"},
    {docv1::CODE_LANGUAGE_LABEL_BASH, "Bash"},
    {docv1::CODE_LANGUAGE_LABEL_BC, "bc"},
    {docv1::CODE_LANGUAGE_LABEL_C, "C"},
    {docv1::CODE_LANGUAGE_LABEL_C_SHARP, "C#"},
    {docv1::CODE_LANGUAGE_LABEL_C_PLUS_PLUS, "C++"},
    {docv1::CODE_LANGUAGE_LABEL_CMAKE, "CMake"},
    {docv1::CODE_LANGUAGE_LABEL_COBOL, "COBOL"},
    {docv1::CODE_LANGUAGE_LABEL_CSS, "CSS"},
    {docv1::CODE_LANGUAGE_LABEL_CEYLON, "Ceylon"},
    {docv1::CODE_LANGUAGE_LABEL_CLOJURE, "Clojure"},
    {docv1::CODE_LANGUAGE_LABEL_CRYSTAL, "Crystal"},
    {docv1::CODE_LANGUAGE_LABEL_CUDA, "Cuda"},
    {docv1::CODE_LANGUAGE_LABEL_CYTHON, "Cython"},
    {docv1::CODE_LANGUAGE_LABEL_D, "D"},
    {docv1::CODE_LANGUAGE_LABEL_DART, "Dart"},
    {docv1::CODE_LANGUAGE_LABEL_DC, "dc"},
    {docv1::CODE_LANGUAGE_LABEL_DOCKERFILE, "Dockerfile"},
    {docv1::CODE_LANGUAGE_LABEL_ELIXIR, "Elixir"},
    {docv1::CODE_LANGUAGE_LABEL_ERLANG, "Erlang"},
    {docv1::CODE_LANGUAGE_LABEL_FORTRAN, "FORTRAN"},
    {docv1::CODE_LANGUAGE_LABEL_FORTH, "Forth"},
    {docv1::CODE_LANGUAGE_LABEL_GO, "Go"},
    {docv1::CODE_LANGUAGE_LABEL_HTML, "HTML"},
    {docv1::CODE_LANGUAGE_LABEL_HASKELL, "Haskell"},
    {docv1::CODE_LANGUAGE_LABEL_HAXE, "Haxe"},
    {docv1::CODE_LANGUAGE_LABEL_JAVA, "Java"},
    {docv1::CODE_LANGUAGE_LABEL_JAVASCRIPT, "JavaScript"},
    {docv1::CODE_LANGUAGE_LABEL_JSON, "JSON"},
    {docv1::CODE_LANGUAGE_LABEL_JULIA, "Julia"},
    {docv1::CODE_LANGUAGE_LABEL_KOTLIN, "Kotlin"},
    {docv1::CODE_LANGUAGE_LABEL_LISP, "Lisp"},
    {docv1::CODE_LANGUAGE_LABEL_LUA, "Lua"},
    {docv1::CODE_LANGUAGE_LABEL_MATLAB, "Matlab"},
    {docv1::CODE_LANGUAGE_LABEL_MOONSCRIPT, "MoonScript"},
    {docv1::CODE_LANGUAGE_LABEL_NIM, "Nim"},
    {docv1::CODE_LANGUAGE_LABEL_OCAML, "OCaml"},
    {docv1::CODE_LANGUAGE_LABEL_OBJECTIVEC, "ObjectiveC"},
    {docv1::CODE_LANGUAGE_LABEL_OCTAVE, "Octave"},
    {docv1::CODE_LANGUAGE_LABEL_PHP, "PHP"},
    {docv1::CODE_LANGUAGE_LABEL_PASCAL, "Pascal"},
    {docv1::CODE_LANGUAGE_LABEL_PERL, "Perl"},
    {docv1::CODE_LANGUAGE_LABEL_PROLOG, "Prolog"},
    {docv1::CODE_LANGUAGE_LABEL_PYTHON, "Python"},
    {docv1::CODE_LANGUAGE_LABEL_RACKET, "Racket"},
    {docv1::CODE_LANGUAGE_LABEL_RUBY, "Ruby"},
    {docv1::CODE_LANGUAGE_LABEL_RUST, "Rust"},
    {docv1::CODE_LANGUAGE_LABEL_SML, "SML"},
    {docv1::CODE_LANGUAGE_LABEL_SQL, "SQL"},
    {docv1::CODE_LANGUAGE_LABEL_SCALA, "Scala"},
    {docv1::CODE_LANGUAGE_LABEL_SCHEME, "Scheme"},
    {docv1::CODE_LANGUAGE_LABEL_SWIFT, "Swift"},
    {docv1::CODE_LANGUAGE_LABEL_TYPESCRIPT, "TypeScript"},
    {docv1::CODE_LANGUAGE_LABEL_UNKNOWN, "unknown"},
    {docv1::CODE_LANGUAGE_LABEL_VISUALBASIC, "VisualBasic"},
    {docv1::CODE_LANGUAGE_LABEL_XML, "XML"},
    {docv1::CODE_LANGUAGE_LABEL_YAML, "YAML"},
    {docv1::CODE_LANGUAGE_LABEL_LATEX, "Latex"},
    {docv1::CODE_LANGUAGE_LABEL_TIKZ, "Tikz"},
    {docv1::CODE_LANGUAGE_LABEL_DOCLANG, "DocLang"},
};

}  // namespace

std::optional<std::string_view> code_language_string(docv1::CodeLanguageLabel tag) {
  for (const auto& [known, name] : kCodeLanguageNames) {
    if (known == tag) return name;
  }
  return std::nullopt;
}

// The BCP-47 code is the lowercase suffix of the proto enum name.
std::optional<std::string> human_language_string(docv1::HumanLanguageLabel tag) {
  if (tag == docv1::HUMAN_LANGUAGE_LABEL_UNSPECIFIED ||
      !docv1::HumanLanguageLabel_IsValid(tag)) {
    return std::nullopt;
  }
  constexpr std::string_view prefix = "HUMAN_LANGUAGE_LABEL_";
  std::string name = docv1::HumanLanguageLabel_Name(tag);
  if (!name.starts_with(prefix)) return std::nullopt;
  std::string code = name.substr(prefix.size());
  std::transform(code.begin(), code.end(), code.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return code;
}

namespace {

// True when the key already satisfies the namespace__field_name rule.
bool conforming_custom_name(std::string_view key) {
  const std::size_t pos = key.find("__");
  return pos != std::string_view::npos && pos > 0 && pos + 2 < key.size();
}

}  // namespace

std::vector<std::pair<std::string, const google::protobuf::Value*>>
ordered_custom_fields(
    const google::protobuf::Map<std::string, google::protobuf::Value>& fields) {
  std::vector<std::pair<std::string, const google::protobuf::Value*>> entries;
  entries.reserve(fields.size());
  for (const auto& [key, value] : fields) entries.emplace_back(key, &value);
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  std::vector<std::string> taken;
  taken.reserve(entries.size());
  for (const auto& entry : entries) taken.push_back(entry.first);
  for (auto& [key, value] : entries) {
    if (conforming_custom_name(key)) continue;
    std::string base = "pipestream__";
    for (const char c : key) {
      const auto byte = static_cast<unsigned char>(c);
      // One replacement per character: UTF-8 continuation bytes fold into
      // their lead byte's underscore.
      if ((byte & 0xc0) == 0x80) continue;
      const bool word = (byte < 0x80 && std::isalnum(byte)) || c == '_';
      base.push_back(word ? c : '_');
    }
    std::string candidate = base;
    int suffix = 2;
    while (std::find(taken.begin(), taken.end(), candidate) != taken.end()) {
      candidate = base + "_" + std::to_string(suffix++);
    }
    *std::find(taken.begin(), taken.end(), key) = candidate;
    key = std::move(candidate);
  }

  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::erase_if(entries, [](const auto& entry) {
    // A null payload vanishes under the dump's exclude-none rule; nulls
    // nested inside values survive.
    return entry.second->kind_case() == google::protobuf::Value::kNullValue ||
           entry.second->kind_case() == google::protobuf::Value::KIND_NOT_SET;
  });
  return entries;
}

std::string escape_html_text(const std::string& text) {
  std::string safe;
  safe.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&': safe.append("&amp;"); break;
      case '<': safe.append("&lt;"); break;
      case '>': safe.append("&gt;"); break;
      default: safe.push_back(c);
    }
  }
  return safe;
}

std::string escape_html_attribute(const std::string& text) {
  std::string safe;
  safe.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&': safe.append("&amp;"); break;
      case '<': safe.append("&lt;"); break;
      case '>': safe.append("&gt;"); break;
      case '"': safe.append("&quot;"); break;
      default: safe.push_back(c);
    }
  }
  return safe;
}

namespace {

constexpr std::string_view kReplacementCharacter = "\xEF\xBF\xBD";

// Escapes text simdutf has already validated as UTF-8.
void append_xml_escaped(std::string& safe, std::string_view text, bool attribute) {
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    switch (c) {
      case '&': safe.append("&amp;"); continue;
      case '<': safe.append("&lt;"); continue;
      case '>': safe.append("&gt;"); continue;
      case '"': safe.append(attribute ? "&quot;" : "\""); continue;
      case '\t': safe.append(attribute ? "&#9;" : "\t"); continue;
      case '\n': safe.append(attribute ? "&#10;" : "\n"); continue;
      case '\r': safe.append(attribute ? "&#13;" : "\r"); continue;
      default: break;
    }
    if (static_cast<unsigned char>(c) < 0x20) {
      safe.append(kReplacementCharacter);
    } else if (text.substr(i, 2) == "\xEF\xBF" && i + 2 < text.size() &&
               (text[i + 2] == '\xBE' || text[i + 2] == '\xBF')) {
      // U+FFFE and U+FFFF are valid UTF-8 but not XML characters.
      safe.append(kReplacementCharacter);
      i += 2;
    } else {
      safe.push_back(c);
    }
  }
}

std::string escape_xml(std::string_view text, bool attribute) {
  std::string safe;
  safe.reserve(text.size());
  while (true) {
    const simdutf::result valid = simdutf::validate_utf8_with_errors(text.data(), text.size());
    if (valid.error == simdutf::error_code::SUCCESS) {
      append_xml_escaped(safe, text, attribute);
      return safe;
    }
    // count is the offset of the first byte that starts no valid sequence;
    // that byte degrades to U+FFFD and validation resumes after it.
    append_xml_escaped(safe, text.substr(0, valid.count), attribute);
    safe.append(kReplacementCharacter);
    text.remove_prefix(valid.count + 1);
  }
}

}  // namespace

std::string escape_xml_text(std::string_view text) { return escape_xml(text, false); }

std::string escape_xml_attribute(std::string_view text) { return escape_xml(text, true); }

std::string picture_description(const docv1::PictureItem& picture) {
  if (picture.has_meta() && picture.meta().has_description()) {
    return picture.meta().description().text();
  }
  for (const auto& annotation : picture.annotations()) {
    if (annotation.has_description()) return annotation.description().text();
  }
  return std::string();
}

std::string picture_classification_class(const docv1::PictureItem& picture) {
  if (picture.has_meta() && picture.meta().has_classification()) {
    // The reference rule: the highest confidence among predictions that
    // carry one; when none does, the first prediction by convention.
    const auto& predictions = picture.meta().classification().predictions();
    const docv1::PictureClassificationPrediction* best = nullptr;
    for (const auto& prediction : predictions) {
      if (!prediction.has_confidence()) continue;
      if (best == nullptr || prediction.confidence() > best->confidence()) {
        best = &prediction;
      }
    }
    if (best == nullptr && !predictions.empty()) best = &predictions[0];
    return best != nullptr ? best->class_name() : std::string();
  }
  for (const auto& annotation : picture.annotations()) {
    if (annotation.has_classification() &&
        !annotation.classification().predicted_classes().empty()) {
      return annotation.classification().predicted_classes(0).class_name();
    }
  }
  return std::string();
}

const docv1::GroupItem* RendererBase::list_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind != ArenaRef::kGroup || parsed.index >= document_.groups_size()) return nullptr;
  const docv1::GroupItem& group = document_.groups(parsed.index);
  const bool list = group.label() == docv1::GROUP_LABEL_LIST || group.label() == docv1::GROUP_LABEL_ORDERED_LIST;
  return list && !excluded_layer(group.content_layer()) ? &group : nullptr;
}

bool RendererBase::printed_labels(const docv1::GroupItem& list) const {
  const std::string* before = nullptr;
  for (const auto& child : list.children()) {
    const ArenaRef ref = parse_ref(child.ref());
    if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) continue;
    const docv1::BaseTextItem& item = document_.texts(ref.index);
    if (item.item_case() != docv1::BaseTextItem::kListItem || item.list_item().marker().empty()) continue;
    const std::string& marker = item.list_item().marker();
    // A byte of a longer character is a letter here, as in "一、".
    const bool says_something = std::ranges::any_of(
        marker, [](unsigned char byte) { return byte >= 0x80 || std::isalnum(byte) != 0; });
    if (!says_something || (before != nullptr && *before == marker)) return false;
    before = &marker;
  }
  return true;
}

std::vector<const docv1::TextItemBase*> RendererBase::caption_bases(
    const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions) {
  std::vector<const docv1::TextItemBase*> bases;
  for (const auto& ref : captions) {
    const ArenaRef resolved = parse_ref(ref.ref());
    if (resolved.kind != ArenaRef::kText ||
        resolved.index >= document_.texts_size()) {
      continue;
    }
    consumed_.insert(ref.ref());
    const auto* base = text_base(document_.texts(resolved.index));
    if (base != nullptr) bases.push_back(base);
  }
  return bases;
}

std::vector<std::string> RendererBase::caption_texts(
    const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions) {
  std::vector<std::string> texts;
  for (const auto* base : caption_bases(captions)) {
    if (!base->text().empty()) texts.push_back(base->text());
  }
  return texts;
}

}  // namespace grparse::render
