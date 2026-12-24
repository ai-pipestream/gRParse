// Internal seams shared by the export renderers (src/render/*.cpp): the
// arena-reference parser, the text-variant accessor, the table grid
// materializer, escape/trim helpers, and the RendererBase walk state. Not
// part of the public API; include/grparse/document_render.h stays the only
// public surface.
#ifndef GRPARSE_RENDER_RENDERER_BASE_H
#define GRPARSE_RENDER_RENDERER_BASE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/struct.pb.h>

#include "ai/pipestream/document/v1/document.pb.h"

namespace ai::pipestream::parse::v1 {
class RenderOmissions;
}

namespace grparse::render {

// A parsed "#/<arena>/<index>" reference. The body and furniture roots and
// anything unparseable resolve to kUnknown; renderers skip those rather than
// guess.
struct ArenaRef {
  enum Kind {
    kText,
    kTable,
    kPicture,
    kGroup,
    kKeyValue,
    kForm,
    kFieldRegion,
    kFieldItem,
    kTrack,
    kUnknown,
  };
  Kind kind = kUnknown;
  int index = -1;
};

ArenaRef parse_ref(const std::string& ref);

// The shared base fields of any text variant that carries a nested base;
// nullptr for CodeItem (inline fields) and unset variants.
const ai::pipestream::document::v1::TextItemBase* text_base(
    const ai::pipestream::document::v1::BaseTextItem& item);

// The number an item is printed with when its marker is one of up to nine
// digits and a dot, as "3.".
std::optional<int> printed_number(const ai::pipestream::document::v1::BaseTextItem& item);

// Heading depth for a section header: docling maps level L to "##"×(L+1) in
// Markdown and <h(L+1)> in HTML, clamped to h6. An unset proto level (0)
// counts as level 1.
int heading_rank(int level);

// Whitespace-trimmed copy, mirroring docling's str.strip() on item text.
std::string trimmed(const std::string& text);

// The fence info string for a code block, preferring the collector's raw
// language string over the enum. Enum names lower-case cleanly except the
// spelled-out punctuation ones.
std::string code_fence_language(const ai::pipestream::document::v1::CodeItem& code);

// The lowercased language name for Markdown fences and HTML `language-*`
// classes, matching docling-core (`UNKNOWN` and `UNSPECIFIED` become empty).
std::string code_export_language(const ai::pipestream::document::v1::CodeItem& code);

// What one document's tables may cost together. Each table is already
// capped on its own, but a document of many capped tables could still
// render gigabytes; a renderer (or the chunker) keeps one budget per
// document and every grid it builds spends from it. The positions bound
// the grid itself. A spanned cell repeats at every position it covers, so
// its extra positions and the text they repeat spend from two more pools:
// without them one cell spanning a large grid would print its text
// millions of times. A table built after the positions run out keeps
// none; a spanned cell whose repeats no longer fit lands at its first
// position only. Either way one stderr line per document reports it to the
// operator, and the budget keeps the account the caller is told through
// (report_omissions): how many tables were cut and by how much, how many
// spans did not repeat, and which tables those were.
class GridBudget {
 public:
  // One table a grid built against this budget did not carry whole (the
  // wire's TruncatedTable). `data` identifies the table until the report
  // resolves it to the item it belongs to.
  struct Table {
    const ai::pipestream::document::v1::TableData* data = nullptr;
    int declared_rows = 0;
    int declared_cols = 0;
    int kept_rows = 0;
    int kept_cols = 0;
    std::int64_t spans_not_repeated = 0;
  };
  // The tables the account names. A document of thousands of capped tables
  // still reports them all in the counts, but lists only this many.
  static constexpr std::size_t kMaximumListedTables = 64;

  static constexpr std::int64_t kDocumentPositions = std::int64_t{1} << 23;
  static constexpr std::int64_t kDocumentRepeatPositions = std::int64_t{1} << 23;
  static constexpr std::int64_t kDocumentRepeatBytes = std::int64_t{1} << 26;
  std::int64_t remaining() const { return remaining_; }
  void spend(std::int64_t positions) { remaining_ -= std::min(positions, remaining_); }

  // Spends `repeats` extra positions of a cell whose text is `bytes` long;
  // false, spending nothing, when either pool would run out.
  bool spend_repeats(std::int64_t repeats, std::int64_t bytes) {
    if (repeats <= 0) return true;
    if (repeats > repeat_positions_) return false;
    if (bytes > 0 && repeats > repeat_bytes_ / bytes) return false;
    repeat_positions_ -= repeats;
    repeat_bytes_ -= repeats * std::max<std::int64_t>(bytes, 0);
    return true;
  }
  std::int64_t repeat_positions_remaining() const { return repeat_positions_; }
  std::int64_t repeat_bytes_remaining() const { return repeat_bytes_; }

  // True on the first truncation of the document, so it logs once.
  bool first_truncation() { return !std::exchange(truncated_, true); }
  bool truncated() const { return truncated_; }

  // Records that `data`, declared rows x cols, kept only its leading
  // kept_rows x kept_cols.
  void note_cut(const ai::pipestream::document::v1::TableData& data, int rows, int cols,
                int kept_rows, int kept_cols);
  // Records one spanned cell of `data` whose text does not repeat at every
  // position it covers. rows x cols is the grid the table kept, which is
  // the grid it declares unless note_cut already said otherwise.
  void note_span_not_repeated(const ai::pipestream::document::v1::TableData& data, int rows,
                              int cols);

  int tables_cut() const { return tables_cut_; }
  std::int64_t rows_dropped() const { return rows_dropped_; }
  std::int64_t columns_dropped() const { return columns_dropped_; }
  std::int64_t spans_not_repeated() const { return spans_not_repeated_; }
  // The affected tables in the order their grids were built, at most
  // kMaximumListedTables of them.
  const std::vector<Table>& tables() const { return tables_; }

 private:
  // The listed entry of `data`, added when it has none and the list still
  // has room; nullptr when the list is full.
  Table* listed(const ai::pipestream::document::v1::TableData& data, int rows, int cols);

  std::int64_t remaining_ = kDocumentPositions;
  std::int64_t repeat_positions_ = kDocumentRepeatPositions;
  std::int64_t repeat_bytes_ = kDocumentRepeatBytes;
  bool truncated_ = false;
  int tables_cut_ = 0;
  std::int64_t rows_dropped_ = 0;
  std::int64_t columns_dropped_ = 0;
  std::int64_t spans_not_repeated_ = 0;
  std::vector<Table> tables_;
};

// Writes what the grids built against `budget` left out onto `out`: the
// counts, and each listed table under the self_ref of the item of
// `document` it belongs to (a table item, or the picture whose chart data
// it is). `document` must be the one those grids were built from. A budget
// that cut nothing leaves `out` as it was, and a null `out` asks for no
// report.
void report_omissions(const GridBudget& budget,
                      const ai::pipestream::document::v1::Document& document,
                      ai::pipestream::parse::v1::RenderOmissions* out);

// The table's cell layout as a row-major pointer grid. The grid field wins
// when populated; otherwise the flat cell list is placed by its offsets.
// A spanned cell appears at every position it covers while `budget` can
// pay for the repeats, and at its first position only once it cannot;
// nullptr marks a position no cell reaches. The declared dimensions are
// untrusted: a grid above a fixed position budget, or above what `budget`
// has left, keeps only its leading rows and columns, a warning goes to
// stderr, and `budget` records the cut for the caller's omission report
// (derived_table_grid caps the same way). A wire grid counts as its row
// count times its widest row, since a jagged grid renders padded to that.
std::vector<std::vector<const ai::pipestream::document::v1::TableCell*>> table_grid(
    const ai::pipestream::document::v1::TableData& data, GridBudget& budget);

// The cell layout the model derives for its computed grid field: a
// num_rows x num_cols rectangle of empty positions that every declared cell
// overwrites wherever it reaches. The wire grid is a redundant projection and
// is not read. An offset past the last row or column is capped, and a
// negative one counts back from the end, as the host language's indexing
// does; an offset so negative that it falls off the front reaches no position
// at all (the model raises there, which an export must not). nullptr marks a
// position no cell covers. Repeats spend from `budget` as in table_grid.
std::vector<std::vector<const ai::pipestream::document::v1::TableCell*>>
derived_table_grid(const ai::pipestream::document::v1::TableData& data, GridBudget& budget);

// The model layer parses hyperlink/uri strings through a URL type whose
// serializer normalizes them; the states this service and its collectors
// produce are covered here: scheme lowercasing and, for the special schemes,
// host lowercasing plus an explicit "/" path when the path is empty. Strings
// without a scheme pass through untouched (path semantics). Exotic
// normalizations (percent-encoding, IDNA) are out of scope and would surface
// in the validation oracles if a producer ever hit them.
std::string normalized_uri(const std::string& uri);

// docling-core's is_safe_hyperlink (#920): whether a hyperlink destination
// may render as a live link. The scheme is read as browsers read it: leading
// controls and spaces are ignored and tab, CR and LF removed anywhere. No
// scheme is a relative reference and a one-letter scheme is a Windows drive;
// both are safe. Otherwise the scheme must be http, https, ftp, ftps, sftp,
// mailto, tel or file. An unsafe destination keeps only the link text.
bool is_safe_hyperlink(std::string_view uri);

// docling-core's markdown_link_destination (#920): an '&' that starts an
// entity ("&name;" or "&#n;") becomes "&amp;", then controls, space, DEL,
// parentheses, angle brackets, double quote and backslash are
// percent-encoded (uppercase hex). Other bytes pass through. A UTF-8
// sequence counts as a word character for the entity check, where Python's
// \w is Unicode-aware; non-letter non-ASCII entity names are the only
// place the two can differ.
std::string markdown_link_destination(std::string_view uri);

// The canonical spelling of a code language tag ("C++", "Python"), or empty
// for an unset, unspecified, or unknown tag.
std::optional<std::string_view> code_language_string(
    ai::pipestream::document::v1::CodeLanguageLabel tag);

// The BCP-47 code of a human language tag ("en"), or empty for an unset,
// unspecified, or unknown tag.
std::optional<std::string> human_language_string(
    ai::pipestream::document::v1::HumanLanguageLabel tag);

// The custom meta fields of one node, in the order the exports emit them.
// The model layer requires a "namespace__field_name" key, so a name without
// one moves under the "pipestream" namespace with every character outside
// [A-Za-z0-9_] folded to an underscore and a _2, _3, ... suffix breaking a
// collision; renaming considers the names in byte order so the suffix always
// lands on the same entry. The result is ordered by the final name, which
// makes an unordered wire map export deterministically. Entries with a null
// payload are dropped: the model's dump excludes them.
std::vector<std::pair<std::string, const google::protobuf::Value*>>
ordered_custom_fields(
    const google::protobuf::Map<std::string, google::protobuf::Value>& fields);

std::string escape_html_text(const std::string& text);

std::string escape_html_attribute(const std::string& text);

// XML 1.0 escaping for the DocLang exports: & < > (and " plus TAB, LF, CR as
// character references in an attribute), with every byte that is not valid
// UTF-8 and every code point outside the XML Char production (C0 controls
// other than TAB, LF, CR; U+FFFE; U+FFFF) replaced by U+FFFD, so a strict XML
// parser accepts the output whatever the source text held.
std::string escape_xml_text(std::string_view text);

std::string escape_xml_attribute(std::string_view text);

// The picture's description text. The meta field wins; the annotation list
// is the fallback for producers that still write description annotations.
// Empty when the picture carries no description.
std::string picture_description(
    const ai::pipestream::document::v1::PictureItem& picture);

// The picture's top classification class name: the highest-confidence meta
// prediction wins, the first annotation classification falls back. Empty
// when the picture carries no classification.
std::string picture_classification_class(
    const ai::pipestream::document::v1::PictureItem& picture);

// Both renderers walk the body tree the same way: resolve each child
// reference, render the item, and record caption items when a table or
// figure claims them so a caption linked into the tree twice never renders
// twice. Only body-layer items render: an unspecified layer is the producer
// default and counts as body, while every other layer (furniture, notes,
// invisible, ...) is one the producer chose deliberately and is excluded
// from the exports.
class RendererBase {
 protected:
  explicit RendererBase(const ai::pipestream::document::v1::Document& document)
      : document_(document) {}

  const ai::pipestream::document::v1::Document& document_;
  std::set<std::string> consumed_;
  // Every table grid this document's render builds spends from it; mutable
  // because the const serializers build grids too.
  mutable GridBudget grid_budget_;

  bool consume(const std::string& ref) { return consumed_.insert(ref).second; }

  // What this render's grids left out, for the entry point to hand its
  // caller once the render is done. A renderer exposes it with a using
  // declaration; the base is inherited privately.
  void report_omissions(ai::pipestream::parse::v1::RenderOmissions* out) const {
    render::report_omissions(grid_budget_, document_, out);
  }

  // True for any content layer the exports leave out: everything except the
  // body layer and the unspecified default.
  bool excluded_layer(ai::pipestream::document::v1::ContentLayer layer) const {
    return layer != ai::pipestream::document::v1::CONTENT_LAYER_BODY &&
           layer != ai::pipestream::document::v1::CONTENT_LAYER_UNSPECIFIED;
  }

  // The list group the reference names; nullptr for anything else and for a
  // list in a layer the exports leave out.
  const ai::pipestream::document::v1::GroupItem* list_at(const std::string& ref) const;

  // Whether the markers of a numbered list are the labels its items show. The
  // markup collectors send them as typed, where "1." again and again, or a sign
  // that stands for a number, counts on from the first.
  bool printed_labels(const ai::pipestream::document::v1::GroupItem& list) const;

  // The caption items a table or figure references, in reference order;
  // entries whose reference does not resolve to a text base are skipped.
  // Each resolved caption is consumed so the tree walk skips it later.
  std::vector<const ai::pipestream::document::v1::TextItemBase*> caption_bases(
      const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::RefItem>&
          captions);

  // The caption texts a table or figure references, in reference order.
  // Each resolved caption is consumed so the tree walk skips it later.
  std::vector<std::string> caption_texts(
      const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::RefItem>&
          captions);
};

}  // namespace grparse::render

#endif
