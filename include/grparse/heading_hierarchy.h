#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/document_assembly.h"

namespace grparse {

// Heading depth over a whole document. Three signals, in order of trust:
// numbering in the heading text ("1", "1.1", "A.", "IV", "Appendix B"),
// the all-caps section words a paper uses without numbers (ABSTRACT,
// REFERENCES), and the heading's size relative to the numbered ones. A
// document that numbers nothing falls back to clustering sizes alone, the
// way the CV path always did. A title (the heading block that opens the
// first page, taller than every other heading) is level 1 and pushes every
// section one level down.

struct HeadingOptions {
  // The whole pass. Off, assign_section_header_levels sets every undecided
  // (level 0) header to level 1 and elects no title; infer_heading_hierarchy
  // itself always runs, its callers consult this.
  bool enabled = true;
  // Collectors whose heading levels are guesses from geometry, re-derived
  // here over the whole document; any other producer's nonzero level wins.
  std::vector<std::string> geometry_collectors{"pdf"};
  // Fold consecutive title lines on the first page into one item.
  bool merge_title_lines = true;
  // Read numbering in the heading text ("1.1", "A.", "IV", "Appendix B")
  // and the all-caps section words as depth. Off, every heading is
  // unnumbered.
  bool use_numbering = true;
  // Decide by measured size what numbering did not: cluster heights, take
  // the nearest numbered cluster, elect a title by size. Off, every
  // undecided heading is depth 1 and no title is elected.
  bool use_style = true;
  // The deepest level assigned, 1..6.
  int max_level = 6;
  // How much smaller a heading must be than the current depth's founding
  // height to found the next depth: below (1 - tolerance) of it. 0.15
  // reproduces the CV path's original 85% rule.
  double style_size_tolerance = 0.15;
  // Numbering-scheme precedence, highest level first (Docling
  // numbering_schemes). Empty keeps the built-in vocabulary. Non-empty, a
  // heading whose numbering is one of these schemes takes depth (position
  // + 1), plus its dotted sub-groups; any other heading is unnumbered and
  // left to the style pass.
  std::vector<ai::pipestream::parse::v1::HeadingNumberingScheme> numbering_schemes;
  // Ordered scheme names when numbering_schemes_raw names custom keyword
  // families defined in numbering_keywords. Empty when numbering_schemes or
  // the built-in vocabulary applies.
  std::vector<std::string> numbering_scheme_names;
  // Extra keyword markers per family for non-English headings (Docling
  // numbering_keywords).
  std::map<std::string, std::vector<std::string>> numbering_keywords;
  // Extra enumerator number words (Docling numbering_number_words).
  std::vector<std::string> numbering_number_words;
  // Refine the style pass with font weight, slant and letter case: among
  // headings of one size, bold ranks above regular, upright above italic,
  // all-caps above mixed case (Docling use_font_style, default true).
  bool use_font_style = true;
  // Take a heading's level from the document's own outline (Document.outline)
  // when a bookmark title matches it (Docling use_bookmarks, default true).
  // A document without an outline is unaffected.
  bool use_bookmarks = true;
  // The minimum normalized title similarity, 0..1, for a bookmark to match
  // (Docling bookmark_match_threshold, default 0.8).
  double bookmark_match_threshold = 0.8;

  // The size ratio the style pass compares by.
  double deeper_below() const { return 1.0 - style_size_tolerance; }
};

// Normalized title similarity in [0, 1]: case, punctuation and runs of
// white space are ignored, then 1 - edit distance / longer length.
double heading_title_similarity(std::string_view a, std::string_view b);

// The levels the outline decides: each header whose best-matching bookmark
// (same page when both name one) reaches the threshold takes that
// bookmark's depth, clamped to max_level. An equal normalized title matches
// without an edit distance; fuzzy matching computes only distances that
// could reach the threshold and stops once a per-document cell budget is
// spent, so the cost stays bounded for large outlines.
std::map<std::string, int32_t> bookmark_levels(
    const std::vector<HeaderHeight>& headers,
    const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::OutlineEntry>& outline,
    const HeadingOptions& options);

struct HeadingReport {
  // Title lines folded into their predecessor.
  int titles_merged = 0;
  // Section headers that became the document's TitleItem.
  int titles_promoted = 0;
  // Section headers whose level was set or changed.
  int levels_assigned = 0;
  // Headers from geometry collectors relabelled as prose: a quoted line, a
  // sentence, or a paragraph a font heuristic called a heading.
  int headings_demoted = 0;
  // Section headers whose level a matching bookmark decided.
  int levels_from_bookmarks = 0;
};

// True when a heading's text reads as prose rather than a heading: it
// opens with a quotation mark, ends with sentence punctuation or a closing
// quotation mark, or runs past thirty words.
bool heading_reads_as_prose(std::string_view text);

// The depth a heading's numbering states: "1" and "A." and "IV" and
// "Appendix A" are 1, "1.1" and "A.1" are 2, "1.1.1" is 3, and so on.
// Absent for an unnumbered heading and for a bare number with no text
// after it (a page number).
std::optional<int> heading_numbering_depth(std::string_view text);

// One heading's numbering under an explicit scheme list: the scheme its
// leading enumerator belongs to and the dotted sub-groups after it
// ("2.3.1 Scope" is ARABIC with two). Where a token reads as two schemes
// ("I." roman or letter, "i." roman or letter), the one listed earlier in
// `allowed` wins. nullopt when the text opens with no listed scheme.
struct SchemeNumbering {
  ai::pipestream::parse::v1::HeadingNumberingScheme scheme =
      ai::pipestream::parse::v1::HEADING_NUMBERING_SCHEME_UNSPECIFIED;
  int sub_groups = 0;
};
std::optional<SchemeNumbering> heading_scheme_numbering(
    std::string_view text,
    const std::vector<ai::pipestream::parse::v1::HeadingNumberingScheme>& allowed);

// The depth a heading takes under an explicit scheme list: the scheme's
// position plus one, plus its sub-groups. nullopt when no listed scheme
// numbers it.
std::optional<int> heading_scheme_depth(
    std::string_view text,
    const std::vector<ai::pipestream::parse::v1::HeadingNumberingScheme>& schemes);

// The Docling name of a scheme ("part", "roman_u", ...) and its inverse;
// the inverse is nullopt for a name Docling does not define.
std::string_view heading_numbering_scheme_name(
    ai::pipestream::parse::v1::HeadingNumberingScheme scheme);
std::optional<ai::pipestream::parse::v1::HeadingNumberingScheme> heading_numbering_scheme_from_name(
    std::string_view name);

// True for an unnumbered heading of one to three all-caps words
// (ABSTRACT, RELATED WORK, ACKNOWLEDGMENTS): a peer of the numbered
// top-level sections.
bool is_section_word_heading(std::string_view text);

// Levels for the headings, see the module comment: numbered depth is the
// level, unnumbered headings take the nearest numbered cluster's, a
// document without numbering clusters heights; title lines (see
// title_lines) report level 1 here and become the TitleItem on a Document.
// Heights compare within one unit only: declared font sizes when every
// heading has one, else the median line heights, as before. The options'
// use_numbering, use_style, max_level and style_size_tolerance select and
// tune the signals (HeadingOptions).
std::map<std::string, int32_t> infer_heading_levels(std::vector<HeaderHeight> headers,
                                                    const HeadingOptions& options = {});

// The self_refs of the headings that form the document's title, in reading
// order: the heading block that opens the first page (lines of similar
// height, each starting within a line height of the one before, none
// numbered) when at least one other heading exists and every other heading
// is visibly smaller than the block's tallest line (below the options'
// deeper_below ratio, 85% by default). Empty when the first page's opening
// heading is no taller than the rest, and when the options turn the style
// signal off.
std::vector<std::string> title_lines(const std::vector<HeaderHeight>& headers,
                                     const HeadingOptions& options = {});

// Runs the whole inference on a Document. Eligible section headers are
// those with level zero or produced only by `options.geometry_collectors`.
// From geometry collectors, a header that reads as prose becomes a TEXT
// item. Consecutive title lines that are also consecutive body children
// merge into the first (text joined with a space, provenance and spans
// carried, the rest retired with every reference renumbered), and the
// title becomes the document's TitleItem, unless the document already has
// one. The remaining eligible headers take their level from
// infer_heading_levels. Idempotent.
HeadingReport infer_heading_hierarchy(ai::pipestream::document::v1::Document* document,
                                      const HeadingOptions& options = {});

// The CV path's pass (document_assembly.h's assign_section_header_levels)
// under a request's tuning: only level-0 headers are eligible, whatever
// `options.geometry_collectors` says. With `options.enabled` false every
// level-0 header becomes level 1 and nothing else changes.
void assign_section_header_levels(ai::pipestream::document::v1::Document* document,
                                  const HeadingOptions& options);

}  // namespace grparse
