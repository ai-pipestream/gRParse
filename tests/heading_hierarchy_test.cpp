// Proves heading depth inference: numbering patterns, all-caps section
// words, the first-page title block (merged into one item on a Document),
// unnumbered headings taking the nearest numbered cluster's depth, the
// legacy height clustering when nothing is numbered, the producer gate
// (a structural collector's level wins, a text-layer collector's is
// re-derived), and idempotence.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "grparse/heading_hierarchy.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;

namespace {

using grparse_test::require;

grparse::HeaderHeight header(const std::string& ref, const std::string& text, double height,
                             int page, double top) {
  grparse::HeaderHeight entry;
  entry.self_ref = ref;
  entry.text = text;
  entry.height = height;
  entry.page = page;
  entry.top = top;
  entry.bottom = top + height;
  return entry;
}

void verify_numbering_depths() {
  using grparse::heading_numbering_depth;
  require(heading_numbering_depth("1 INTRODUCTION") == 1, "1");
  require(heading_numbering_depth("2. Background") == 1, "2.");
  require(heading_numbering_depth("3.1 TRAINING THE MODEL") == 2, "3.1");
  require(heading_numbering_depth("4.2.3 Details") == 3, "4.2.3");
  require(heading_numbering_depth("10) Results") == 1, "10)");
  require(heading_numbering_depth("A. Proofs") == 1, "A.");
  require(heading_numbering_depth("B) More proofs") == 1, "B)");
  require(heading_numbering_depth("A.1 Lemma") == 2, "A.1");
  require(heading_numbering_depth("IV. Evaluation") == 1, "IV.");
  require(heading_numbering_depth("I INTRODUCTION") == 1, "I followed by a capital word");
  require(heading_numbering_depth("Appendix A") == 1, "Appendix A");
  require(heading_numbering_depth("APPENDIX B.2 Extra tables") == 2, "APPENDIX B.2");
  require(heading_numbering_depth("Appendix: proofs") == 1, "Appendix with words");
  require(!heading_numbering_depth("ABSTRACT").has_value(), "a word is not numbering");
  require(!heading_numbering_depth("12").has_value(), "a bare number is a page number");
  require(!heading_numbering_depth("2023 was a year").has_value(), "a year is not numbering");
  require(!heading_numbering_depth("A short heading").has_value(), "the article A is a word");
  require(!heading_numbering_depth("I think so").has_value(), "the pronoun I is a word");
  require(!heading_numbering_depth("F. Scott Fitzgerald (1925). Public domain text from the "
                                   "Project Gutenberg transcription.").has_value(),
          "an initial opening a long line is not an enumerator");
  require(heading_numbering_depth("F. Scott Fitzgerald") == 1,
          "a short line opening with a letter and a period still counts as enumerated");
  require(!heading_numbering_depth("").has_value(), "empty");
}

void verify_section_words() {
  using grparse::is_section_word_heading;
  require(is_section_word_heading("ABSTRACT"), "ABSTRACT");
  require(is_section_word_heading("RELATED WORK"), "RELATED WORK");
  require(is_section_word_heading(" ACKNOWLEDGMENTS "), "padded");
  require(!is_section_word_heading("1 INTRODUCTION"), "numbered");
  require(!is_section_word_heading("Anonymous authors"), "mixed case");
  require(!is_section_word_heading("A B"), "too few letters");
  require(!is_section_word_heading("ONE TWO THREE FOUR"), "too many words");
}

// The paper's headings: two title lines, an authors line, ABSTRACT, and
// numbered sections all 12 high, one of them with a subsection.
std::vector<grparse::HeaderHeight> paper_headings() {
  return {
      header("#/texts/56", "CODE DIFFUSION MODELS ARE CONTINUOUS HUMAN", 17.2, 1, 76),
      header("#/texts/57", "NOISE OPERATORS", 13.8, 1, 100),
      header("#/texts/58", "Anonymous authors", 10.0, 1, 135),
      header("#/texts/60", "ABSTRACT", 12.0, 1, 185),
      header("#/texts/62", "1 INTRODUCTION", 12.0, 1, 383),
      header("#/texts/134", "2 BACKGROUND", 12.0, 2, 477),
      header("#/texts/206", "3.1 TRAINING THE DIFFUSION MODEL", 11.0, 3, 633),
      header("#/texts/588", "REFERENCES", 12.0, 9, 100),
  };
}

void verify_paper_levels() {
  const auto title = grparse::title_lines(paper_headings());
  require(title == std::vector<std::string>{"#/texts/56", "#/texts/57"},
          "the two adjacent lines opening page 1 are the title");
  const auto levels = grparse::infer_heading_levels(paper_headings());
  require(levels.at("#/texts/56") == 1 && levels.at("#/texts/57") == 1, "title lines report level 1");
  require(levels.at("#/texts/60") == 1, "ABSTRACT is a peer of the numbered sections");
  require(levels.at("#/texts/62") == 1 && levels.at("#/texts/134") == 1, "1 and 2 are level 1");
  require(levels.at("#/texts/206") == 2, "3.1 is level 2");
  require(levels.at("#/texts/588") == 1, "REFERENCES is level 1");
  require(levels.at("#/texts/58") == 2,
          "the unnumbered authors line takes the nearest cluster, the subsections");
}

// Without a title the numbered depth is the level; an unnumbered heading
// takes the nearest cluster.
void verify_numbering_without_title() {
  const std::vector<grparse::HeaderHeight> headings = {
      header("#/texts/1", "1 Scope", 20, 1, 100),
      header("#/texts/2", "1.1 Purpose", 14, 1, 200),
      header("#/texts/3", "Overview", 19, 1, 300),
      header("#/texts/4", "Notes", 14.5, 1, 400),
      header("#/texts/5", "2 Terms", 20, 2, 100),
  };
  const auto levels = grparse::infer_heading_levels(headings);
  require(levels.at("#/texts/1") == 1 && levels.at("#/texts/5") == 1, "numbered depth 1");
  require(levels.at("#/texts/2") == 2, "numbered depth 2");
  require(levels.at("#/texts/3") == 1, "unnumbered near the depth-1 cluster");
  require(levels.at("#/texts/4") == 2, "unnumbered near the depth-2 cluster");
}

// Nothing numbered: the legacy clustering, tallest first, 85% rule, and a
// first heading that is no taller than a later one is no title.
void verify_legacy_clustering() {
  const std::vector<grparse::HeaderHeight> headings = {
      header("#/texts/0", "Chapter", 40, 1, 100),
      header("#/texts/1", "Subsection", 20, 1, 300),
      header("#/texts/2", "Another chapter", 40, 1, 600),
      header("#/texts/3", "Unmeasured", 0, 1, 700),
  };
  require(grparse::title_lines(headings).empty(), "equal heights make no title");
  require(grparse::title_lines({header("#/texts/0", "Only", 40, 1, 100)}).empty(),
          "a lone heading is no title");
  const auto levels = grparse::infer_heading_levels(headings);
  require(levels.at("#/texts/0") == 1 && levels.at("#/texts/2") == 1, "tallest cluster is 1");
  require(levels.at("#/texts/1") == 2, "smaller is 2");
  require(levels.at("#/texts/3") == 1, "no height, level 1");
  require(grparse::infer_heading_levels({}).empty(), "no headings, no levels");
}

// The request's tuning (HeadingHierarchyOptions): numbering off makes every
// heading unnumbered, style off pins every undecided heading to 1 and elects
// no title, max_level caps the depth, and the size tolerance moves the
// clustering threshold.
void verify_heading_options() {
  const std::vector<grparse::HeaderHeight> numbered = {
      header("#/texts/1", "1 Scope", 20, 1, 100),
      header("#/texts/2", "1.1 Purpose", 14, 1, 200),
      header("#/texts/3", "1.1.1 Detail", 10, 1, 300),
      header("#/texts/4", "Overview", 19, 1, 400),
  };
  grparse::HeadingOptions no_numbering;
  no_numbering.use_numbering = false;
  const auto by_size = grparse::infer_heading_levels(numbered, no_numbering);
  require(by_size.at("#/texts/1") == 1 && by_size.at("#/texts/4") == 1,
          "numbering off: the tallest cluster is 1 whatever the text says");
  require(by_size.at("#/texts/2") == 2 && by_size.at("#/texts/3") == 3,
          "numbering off: the smaller headings cluster by size alone");

  grparse::HeadingOptions no_style;
  no_style.use_style = false;
  const auto by_numbering = grparse::infer_heading_levels(numbered, no_style);
  require(by_numbering.at("#/texts/3") == 3, "style off: numbering still decides");
  require(by_numbering.at("#/texts/4") == 1, "style off: an unnumbered heading stays at 1");
  const std::vector<grparse::HeaderHeight> titled = {
      header("#/texts/0", "A Grand Title", 40, 1, 50),
      header("#/texts/1", "1 Scope", 20, 1, 100),
      header("#/texts/2", "2 Terms", 20, 2, 100),
  };
  require(!grparse::title_lines(titled).empty(), "by default the tall opener is the title");
  require(grparse::title_lines(titled, no_style).empty(), "style off: no title is elected");

  grparse::HeadingOptions capped;
  capped.max_level = 2;
  require(grparse::infer_heading_levels(numbered, capped).at("#/texts/3") == 2,
          "max_level caps the numbered depth");

  // A second 40 keeps the opener from being elected title under the strict
  // tolerance, so the clustering rule is what the two runs compare.
  const std::vector<grparse::HeaderHeight> near_sizes = {
      header("#/texts/0", "Chapter", 40, 1, 100),
      header("#/texts/1", "Section", 36, 1, 300),
      header("#/texts/2", "Another chapter", 40, 1, 600),
  };
  require(grparse::infer_heading_levels(near_sizes).at("#/texts/1") == 1,
          "36 is within 85% of 40: the same level by default");
  grparse::HeadingOptions strict;
  strict.style_size_tolerance = 0.05;
  require(grparse::infer_heading_levels(near_sizes, strict).at("#/texts/1") == 2,
          "a 5% tolerance makes 36 one level deeper than 40");
}

// Font sizes beat heights when every heading declares one.
void verify_font_sizes_win_when_complete() {
  std::vector<grparse::HeaderHeight> headings = {
      header("#/texts/0", "Big by height", 40, 1, 100),
      header("#/texts/1", "Small by height", 20, 1, 300),
  };
  headings[0].font_size = 10;
  headings[1].font_size = 18;
  const auto levels = grparse::infer_heading_levels(headings);
  require(levels.at("#/texts/1") == 1 && levels.at("#/texts/0") == 2, "font sizes decide");
}

// --- Document side -------------------------------------------------------

docv1::Document base_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(612);
  page.mutable_size()->set_height(792);
  return document;
}

std::string add_header(docv1::Document* document, const std::string& text, int level, double top,
                       double height, const char* collector, double left = 108,
                       double right = 504) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* item = document->add_texts()->mutable_section_header();
  item->set_level(level);
  auto* base = item->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  base->set_text(text);
  auto* prov = base->add_prov();
  prov->set_page_no(1);
  auto* box = prov->mutable_bbox();
  box->set_l(left);
  box->set_r(right);
  box->set_t(top);
  box->set_b(top + height);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  auto* span = base->add_spans();
  span->mutable_range()->set_start(0);
  span->mutable_range()->set_end(static_cast<int32_t>(text.size()));
  span->set_font_family("Serif");
  if (collector != nullptr) base->add_source()->mutable_collector()->set_collector(collector);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

std::string add_prose(docv1::Document* document, const std::string& text, double top) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text(text);
  auto* prov = base->add_prov();
  prov->set_page_no(1);
  auto* box = prov->mutable_bbox();
  box->set_l(108);
  box->set_r(504);
  box->set_t(top);
  box->set_b(top + 10);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  base->add_source()->mutable_collector()->set_collector("pdf");
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

// A pdf-collector document with the paper's shape: producer levels are
// per-page guesses and get re-derived, the title lines merge into one item
// with provenance, spans and body references carried and renumbered.
void verify_document_title_merge_and_levels() {
  docv1::Document document = base_document();
  const std::string line_1 = add_header(&document, "CODE DIFFUSION MODELS", 1, 76, 17.2, "pdf");
  const std::string line_2 = add_header(&document, "NOISE OPERATORS", 2, 100, 13.8, "pdf", 108, 243);
  add_header(&document, "Anonymous authors", 4, 135, 10.0, "pdf", 114, 200);
  add_prose(&document, "Paper under double-blind review", 146);
  add_header(&document, "ABSTRACT", 3, 185, 12.0, "pdf", 278, 334);
  const std::string prose = add_prose(&document, "Diffusion for code generates code", 210);
  add_header(&document, "1 INTRODUCTION", 3, 383, 12.0, "pdf", 108, 206);
  add_header(&document, "3.1 TRAINING", 1, 633, 11.0, "pdf", 108, 300);
  // A reference into the second title line from elsewhere follows it.
  document.mutable_texts(5)->mutable_text()->mutable_base()->add_children()->set_ref(line_2);

  const grparse::HeadingReport report = grparse::infer_heading_hierarchy(&document);
  require(report.titles_merged == 1 && report.titles_promoted == 1,
          "the second title line folds into the first, which becomes the title");
  require(document.texts_size() == 7, "the arena shrank by one");
  require(document.texts(0).item_case() == docv1::BaseTextItem::kTitle, "the title is a TitleItem");
  const auto& title = document.texts(0).title().base();
  require(title.text() == "CODE DIFFUSION MODELS NOISE OPERATORS", "title text joins");
  require(title.label() == docv1::DOC_ITEM_LABEL_TITLE && title.self_ref() == "#/texts/0",
          "the title keeps its reference and takes the title label");
  require(title.prov_size() == 2, "both lines' boxes stay");
  require(title.spans_size() == 2 && title.spans(1).range().start() == 22,
          "the second line's span shifts past the first line and the space");
  require(document.body().children_size() == 7 && document.body().children(1).ref() == "#/texts/1",
          "body references renumber");
  require(document.texts(4).text().base().children(0).ref() == "#/texts/0",
          "a reference into the folded line follows it to the title");
  require(document.texts(1).section_header().level() == 2, "the authors line joins the subsections");
  require(document.texts(3).section_header().level() == 1, "ABSTRACT is level 1");
  require(document.texts(5).section_header().level() == 1, "1 INTRODUCTION is level 1");
  require(document.texts(6).section_header().level() == 2, "3.1 is level 2");
  require(report.levels_assigned == 4, "four levels changed: authors, ABSTRACT, 1, 3.1");

  const docv1::Document once = document;
  const grparse::HeadingReport again = grparse::infer_heading_hierarchy(&document);
  require(again.titles_merged == 0 && again.titles_promoted == 0 && again.levels_assigned == 0 &&
              google::protobuf::util::MessageDifferencer::Equals(once, document),
          "a second run changes nothing");
}

// Span ranges count code points: a folded line's spans shift by the
// head's code points, not its bytes, and past whitespace trimmed from the
// tail.
void verify_title_merge_shifts_spans_by_code_points() {
  docv1::Document document = base_document();
  add_header(&document, "CODE DIFFUSION M\xC3\x96" "DELS", 1, 76, 17.2, "pdf");
  add_header(&document, "  NOISE OPERATORS", 2, 100, 13.8, "pdf", 108, 243);
  auto* tail_span = document.mutable_texts(1)->mutable_section_header()->mutable_base()->mutable_spans(0);
  tail_span->mutable_range()->set_start(2);  // "NOISE OPERATORS"
  add_header(&document, "Anonymous authors", 4, 135, 10.0, "pdf", 114, 200);
  add_prose(&document, "Paper under double-blind review", 146);
  add_header(&document, "ABSTRACT", 3, 185, 12.0, "pdf", 278, 334);
  add_prose(&document, "Diffusion for code generates code", 210);
  const grparse::HeadingReport report = grparse::infer_heading_hierarchy(&document);
  require(report.titles_merged == 1, "the title lines fold");
  const auto& title = document.texts(0).title().base();
  require(title.text() == "CODE DIFFUSION M\xC3\x96" "DELS NOISE OPERATORS", "title text joins");
  require(title.spans_size() == 2 && title.spans(1).range().start() == 22 &&
              title.spans(1).range().end() == 37,
          "the second line's span lands on its words in code points");
}

// A line's charspan and its link are about its own words, wherever the title
// has them: the link in the text, the charspan in the text as it was read. Of
// the blanks a line ends in the title keeps one.
void verify_title_merge_keeps_what_is_said_about_a_line(const std::string& blanks) {
  const std::string link = "https://example.invalid/noise";
  const int size = static_cast<int>(blanks.size());
  docv1::Document document = base_document();
  add_header(&document, "CODE DIFFUSION M\xC3\x96" "DELS" + blanks, 1, 76, 17.2, "pdf");
  add_header(&document, "  NOISE OPERATORS", 2, 100, 13.8, "pdf", 108, 243);
  const auto header = [&document](int index) {
    return document.mutable_texts(index)->mutable_section_header()->mutable_base();
  };
  header(0)->set_orig("CODE  DIFFUSION M\xC3\x96" "DELS" + blanks);
  header(0)->mutable_prov(0)->mutable_charspan()->set_end(22 + size);
  header(0)->mutable_spans(0)->mutable_range()->set_end(21 + size);
  header(1)->mutable_prov(0)->mutable_charspan()->set_start(2);
  header(1)->mutable_prov(0)->mutable_charspan()->set_end(17);
  header(1)->set_hyperlink(link);
  add_header(&document, "Anonymous authors", 4, 135, 10.0, "pdf", 114, 200);
  add_prose(&document, "Paper under double-blind review", 146);
  add_header(&document, "ABSTRACT", 3, 185, 12.0, "pdf", 278, 334);
  add_prose(&document, "Diffusion for code generates code", 210);
  require(grparse::infer_heading_hierarchy(&document).titles_merged == 1, "the title lines fold");
  const auto& title = document.texts(0).title().base();
  const int kept = std::min(size, 1);
  require(title.prov(0).charspan().start() == 0 && title.prov(0).charspan().end() == 22 + kept,
          "the first line's charspan ends before the second line");
  require(title.spans(0).range().start() == 0 && title.spans(0).range().end() == 21 + kept,
          "and so does its span");
  require(title.orig() == "CODE  DIFFUSION M\xC3\x96" "DELS NOISE OPERATORS", "as it was read");
  require(title.prov(1).charspan().start() == 23 && title.prov(1).charspan().end() == 38,
          "the second line's charspan lands on its words");
  require(!title.has_hyperlink(), "the title as a whole is no link");
  const auto linked = std::ranges::find(title.spans(), link, &docv1::InlineSpan::hyperlink);
  require(linked != title.spans().end() && linked->range().start() == 22 &&
              linked->range().end() == 37,
          "the second line's words keep their link");
}

// A geometry collector's headings that read as prose go back to being
// text; a structural producer's stay whatever they say.
void verify_prose_headings_demoted() {
  using grparse::heading_reads_as_prose;
  require(heading_reads_as_prose("\xE2\x80\x9CI\xE2\x80\x99m p-paralysed with happiness.\xE2\x80\x9D"),
          "a quoted line");
  require(heading_reads_as_prose("I told him."), "a sentence");
  require(heading_reads_as_prose("Her host looked at her incredulously."), "another sentence");
  require(!heading_reads_as_prose("1. West Egg"), "a numbered heading");
  require(!heading_reads_as_prose("ABSTRACT"), "a section word");
  require(!heading_reads_as_prose("2.1 The Garage on the Edge of the Waste Land"), "a long heading");
  require(!heading_reads_as_prose("Results: an overview"), "a colon is not sentence punctuation");

  docv1::Document document = base_document();
  add_header(&document, "The Great Gatsby Reset", 1, 60, 43, "pdf");
  add_header(&document, "1. West Egg", 1, 120, 13, "pdf");
  const std::string quoted =
      add_header(&document, "\xE2\x80\x9CI\xE2\x80\x99" "d like to.\xE2\x80\x9D", 2, 300, 10, "pdf");
  add_header(&document, "This annoyed me.", 2, 400, 10, "libreoffice");
  const grparse::HeadingReport report = grparse::infer_heading_hierarchy(&document);
  require(report.headings_demoted == 1, "one heading is demoted");
  require(document.texts(2).item_case() == docv1::BaseTextItem::kText &&
              document.texts(2).text().base().label() == docv1::DOC_ITEM_LABEL_TEXT &&
              document.texts(2).text().base().self_ref() == quoted &&
              document.texts(2).text().base().prov_size() == 1,
          "the quoted line is a text item again with its reference and box");
  require(document.texts(3).item_case() == docv1::BaseTextItem::kSectionHeader &&
              document.texts(3).section_header().level() == 2,
          "a structural producer's heading is not touched");
  require(document.texts(0).item_case() == docv1::BaseTextItem::kTitle &&
              document.texts(1).section_header().level() == 1,
          "the title is promoted and the numbered heading is level 1");
}

// A structural producer's level is kept; a level-less header beside it is
// still inferred; title lines are not merged when they are not consecutive
// body children.
void verify_producer_levels_win() {
  docv1::Document document = base_document();
  add_header(&document, "Sample Document", 1, 60, 30, "libreoffice");
  add_prose(&document, "between the lines", 95);
  add_header(&document, "Second line", 2, 110, 30, "libreoffice");
  add_header(&document, "Headings", 4, 200, 20, "libreoffice");
  const std::string levelless = add_header(&document, "2 Lists", 0, 300, 20, nullptr);
  const grparse::HeadingReport report = grparse::infer_heading_hierarchy(&document);
  require(report.titles_merged == 0, "nothing merges across a paragraph");
  require(document.texts(0).section_header().level() == 1 &&
              document.texts(2).section_header().level() == 2 &&
              document.texts(3).section_header().level() == 4,
          "a structural producer's levels stay");
  require(document.texts(4).section_header().level() == 1 && report.levels_assigned == 1,
          "the level-less header takes its numbered depth");

  grparse::HeadingOptions no_merge;
  docv1::Document adjacent = base_document();
  add_header(&adjacent, "One", 0, 60, 30, nullptr);
  add_header(&adjacent, "Two", 0, 95, 30, nullptr);
  add_header(&adjacent, "1 Small", 0, 300, 12, nullptr);
  no_merge.merge_title_lines = false;
  const grparse::HeadingReport unmerged = grparse::infer_heading_hierarchy(&adjacent, no_merge);
  require(adjacent.texts_size() == 3 && unmerged.titles_promoted == 0 &&
              adjacent.texts(0).section_header().level() == 1 &&
              adjacent.texts(1).section_header().level() == 1 &&
              adjacent.texts(2).section_header().level() == 1,
          "with merging off a two-line title stays two level-1 headers and nothing is promoted");
}

}  // namespace

void verify_numbering_schemes() {
  namespace parsev1 = ai::pipestream::parse::v1;
  using grparse::heading_scheme_depth;
  const std::vector<parsev1::HeadingNumberingScheme> legal = {
      parsev1::HEADING_NUMBERING_SCHEME_PART, parsev1::HEADING_NUMBERING_SCHEME_DIVISION,
      parsev1::HEADING_NUMBERING_SCHEME_SUBDIVISION, parsev1::HEADING_NUMBERING_SCHEME_ARABIC,
      parsev1::HEADING_NUMBERING_SCHEME_ALPHA_L, parsev1::HEADING_NUMBERING_SCHEME_ROMAN_L};
  require(heading_scheme_depth("PART I General provisions", legal) == 1, "part");
  require(heading_scheme_depth("Division 2 Licensing", legal) == 2, "division");
  require(heading_scheme_depth("Subdivision A Applications", legal) == 3,
          "subdivision is matched whole, not as division");
  require(heading_scheme_depth("12 Definitions", legal) == 4, "arabic");
  require(heading_scheme_depth("12.3 Scope of terms", legal) == 5,
          "arabic dotted sub-groups deepen");
  require(heading_scheme_depth("(a) the applicant", legal) == 5, "alpha_l");
  require(heading_scheme_depth("(iv) the fee", legal) == 6, "roman_l");
  require(!heading_scheme_depth("CHAPTER 3 Offences", legal).has_value(),
          "an unlisted scheme does not number");
  require(!heading_scheme_depth("Introduction", legal).has_value(), "no enumerator");
  // "(i)" reads as roman_l or alpha_l; the earlier listed scheme wins.
  const std::vector<parsev1::HeadingNumberingScheme> alpha_first = {
      parsev1::HEADING_NUMBERING_SCHEME_ALPHA_L, parsev1::HEADING_NUMBERING_SCHEME_ROMAN_L};
  require(heading_scheme_depth("(i) first item", alpha_first) == 1, "alpha_l listed first");
  const std::vector<parsev1::HeadingNumberingScheme> roman_first = {
      parsev1::HEADING_NUMBERING_SCHEME_ROMAN_L, parsev1::HEADING_NUMBERING_SCHEME_ALPHA_L};
  require(heading_scheme_depth("(i) first item", roman_first) == 1, "roman_l listed first");
  require(heading_scheme_depth("(b) second item", roman_first) == 2, "b is only alpha_l");
  const std::vector<parsev1::HeadingNumberingScheme> upper = {
      parsev1::HEADING_NUMBERING_SCHEME_ROMAN_U, parsev1::HEADING_NUMBERING_SCHEME_ALPHA_U};
  require(heading_scheme_depth("IV. Remedies", upper) == 1, "roman_u");
  require(heading_scheme_depth("B. Remedies", upper) == 2, "alpha_u");
  require(heading_scheme_depth("I. Overview", upper) == 1, "I. prefers the listed roman_u");

  for (int value = 1; value <= 10; ++value) {
    const auto scheme = static_cast<parsev1::HeadingNumberingScheme>(value);
    const std::string_view name = grparse::heading_numbering_scheme_name(scheme);
    require(!name.empty() && grparse::heading_numbering_scheme_from_name(name) == scheme,
            "every scheme round-trips by its Docling name");
  }
  require(!grparse::heading_numbering_scheme_from_name("section").has_value(),
          "an unknown Docling name has no scheme");

  // The order decides the levels end to end.
  grparse::HeadingOptions options;
  options.use_style = false;
  options.numbering_schemes = {parsev1::HEADING_NUMBERING_SCHEME_ALPHA_U,
                               parsev1::HEADING_NUMBERING_SCHEME_ARABIC};
  const auto levels = grparse::infer_heading_levels(
      {header("#/texts/0", "A. Scope", 12, 1, 10), header("#/texts/1", "1 Terms", 12, 1, 40),
       header("#/texts/2", "1.1 Defined terms", 12, 1, 70),
       header("#/texts/3", "Background", 12, 1, 100)},
      options);
  require(levels.at("#/texts/0") == 1 && levels.at("#/texts/1") == 2 &&
              levels.at("#/texts/2") == 3 && levels.at("#/texts/3") == 1,
          "scheme order sets depth; an unnumbered heading stays at the top without style");
}

void verify_bookmarks_and_font_style() {
  require(grparse::heading_title_similarity("1.2 Scope of Work", "1.2  scope of work.") == 1.0,
          "case, punctuation and spacing do not count");
  require(grparse::heading_title_similarity("Introduction", "Conclusion") < 0.8,
          "different titles are dissimilar");
  require(grparse::heading_title_similarity("Methods", "Method") > 0.8, "a near miss is close");

  google::protobuf::RepeatedPtrField<docv1::OutlineEntry> outline;
  const auto add = [&outline](const std::string& title, int level, int page) {
    auto* entry = outline.Add();
    entry->set_title(title);
    entry->set_level(level);
    if (page > 0) entry->set_page_no(page);
  };
  add("Background", 1, 2);
  add("Prior work", 3, 2);
  add("Results", 2, 0);
  const std::vector<grparse::HeaderHeight> headers = {
      header("#/texts/0", "Background", 12, 2, 10), header("#/texts/1", "Prior Work", 12, 2, 40),
      header("#/texts/2", "Results", 12, 5, 10), header("#/texts/3", "Prior work", 12, 7, 10),
      header("#/texts/4", "Appendix", 12, 8, 10)};
  grparse::HeadingOptions options;
  auto levels = grparse::bookmark_levels(headers, outline, options);
  require(levels.at("#/texts/0") == 1 && levels.at("#/texts/1") == 3,
          "matching bookmarks on the same page set the level");
  require(levels.at("#/texts/2") == 2, "a bookmark without a page matches any page");
  require(!levels.contains("#/texts/3"), "a bookmark on another page does not match");
  require(!levels.contains("#/texts/4"), "an unmatched heading is left to the other passes");
  options.max_level = 2;
  require(grparse::bookmark_levels(headers, outline, options).at("#/texts/1") == 2,
          "max_level clamps a bookmark level");
  options.max_level = 6;
  options.bookmark_match_threshold = 1.0;
  require(!grparse::bookmark_levels({header("#/texts/9", "Methods", 12, 0, 0)},
                                    [] {
                                      google::protobuf::RepeatedPtrField<docv1::OutlineEntry> o;
                                      o.Add()->set_title("Method");
                                      o.Mutable(0)->set_level(1);
                                      return o;
                                    }(),
                                    options)
               .contains("#/texts/9"),
          "the threshold is honoured");
  options.bookmark_match_threshold = 0.8;
  options.use_bookmarks = false;
  require(grparse::bookmark_levels(headers, outline, options).empty(),
          "use_bookmarks false ignores the outline");

  // Document level: the outline overrides numbering and is counted.
  docv1::Document document;
  auto* section = document.add_texts()->mutable_section_header();
  section->mutable_base()->set_self_ref("#/texts/0");
  section->mutable_base()->set_text("1 Background");
  auto* entry = document.add_outline();
  entry->set_title("1 Background");
  entry->set_level(4);
  grparse::HeadingOptions doc_options;
  doc_options.geometry_collectors.clear();
  const auto report = grparse::infer_heading_hierarchy(&document, doc_options);
  require(report.levels_from_bookmarks == 1 && document.texts(0).section_header().level() == 4,
          "infer_heading_hierarchy applies the bookmark level over numbering");

  // Font style: same size, bold founds the upper level.
  auto styled = [](const std::string& ref, const std::string& text, bool bold, bool italic) {
    grparse::HeaderHeight entry = header(ref, text, 14, 3, 0);
    entry.has_font_style = true;
    entry.bold = bold;
    entry.italic = italic;
    return entry;
  };
  grparse::HeadingOptions style;
  const auto ranked = grparse::infer_heading_levels(
      {styled("#/a", "Overview", false, false), styled("#/b", "Scope", true, false),
       styled("#/c", "Notes", false, true), styled("#/d", "Terms", true, false)},
      style);
  require(ranked.at("#/b") == 1 && ranked.at("#/d") == 1 && ranked.at("#/a") == 2 &&
              ranked.at("#/c") == 3,
          "bold above regular above italic at one size");
  style.use_font_style = false;
  const auto flat = grparse::infer_heading_levels(
      {styled("#/a", "Overview", false, false), styled("#/b", "Scope", true, false)}, style);
  require(flat.at("#/a") == 1 && flat.at("#/b") == 1, "use_font_style false ranks by size only");
  style.use_font_style = true;
  grparse::HeaderHeight plain = header("#/p", "Plain", 14, 3, 0);
  const auto neutral = grparse::infer_heading_levels({styled("#/b", "Scope", true, false), plain},
                                                     style);
  require(neutral.at("#/p") == 1 && neutral.at("#/b") == 1,
          "a heading without font information ranks by size alone");
}

// Thousands of headings against thousands of bookmarks of the same shape:
// every pair is a candidate, which a full edit distance per pair cannot
// finish in the test's time. Exact titles match through the index, near
// misses still match fuzzily, and the wrong page still refuses a match.
void verify_bookmark_matching_scales() {
  constexpr int kCount = 4000;
  const auto title = [](int i) {
    return std::format("Part {:04} the measured behaviour of subsystem {:04}", i, kCount - i);
  };
  google::protobuf::RepeatedPtrField<docv1::OutlineEntry> outline;
  for (int i = 0; i < kCount; ++i) {
    auto* entry = outline.Add();
    entry->set_title(title(i));
    entry->set_level(1 + i % 5);
  }
  std::vector<grparse::HeaderHeight> headers;
  for (int i = 0; i < kCount; ++i) {
    std::string text = title(i);
    // Every four hundredth heading carries a typo, so only a fuzzy match
    // finds it.
    if (i % 400 == 7) text.replace(text.find("measured"), 8, "measurd");
    headers.push_back(header(std::format("#/texts/{}", i), text, 12, 0, 0));
  }
  grparse::HeadingOptions options;
  const auto levels = grparse::bookmark_levels(headers, outline, options);
  require(static_cast<int>(levels.size()) == kCount, "every heading finds its bookmark");
  for (int i = 0; i < kCount; ++i) {
    require(levels.at(std::format("#/texts/{}", i)) == 1 + i % 5,
            std::format("heading {} takes its own bookmark's level", i));
  }

  // A threshold of zero makes every bookmark a candidate for every heading;
  // the cell budget still bounds the work and exact titles still match.
  options.bookmark_match_threshold = 0.0;
  const auto loose = grparse::bookmark_levels(headers, outline, options);
  require(loose.at("#/texts/0") == 1 &&
              loose.at(std::format("#/texts/{}", kCount - 1)) == 1 + (kCount - 1) % 5,
          "exact titles match whatever the threshold");
}

// Exact heights differ inside one size bucket: style decides the depth
// within the bucket, so both bold headings share a depth above the regular
// one whatever order their exact heights put them in.
void verify_font_style_within_a_size_bucket() {
  // No page, so no first-page title block is elected and only the size
  // clustering decides.
  auto styled = [](const std::string& ref, const std::string& text, double height, bool bold) {
    grparse::HeaderHeight entry = header(ref, text, height, 0, 0);
    entry.has_font_style = true;
    entry.bold = bold;
    return entry;
  };
  grparse::HeadingOptions options;
  const auto levels = grparse::infer_heading_levels(
      {styled("#/bold-tall", "Scope", 12.0, true), styled("#/regular", "Overview", 11.98, false),
       styled("#/bold-short", "Terms", 11.96, true)},
      options);
  require(levels.at("#/bold-tall") == 1 && levels.at("#/bold-short") == 1,
          "both bold headings of one size share the top depth");
  require(levels.at("#/regular") == 2, "the regular heading of that size sits below them");

  // A visibly smaller bucket starts below every depth the larger one used.
  const auto two_sizes = grparse::infer_heading_levels(
      {styled("#/a", "Scope", 16.0, true), styled("#/b", "Overview", 15.9, false),
       styled("#/c", "Detail", 11.0, true)},
      options);
  require(two_sizes.at("#/a") == 1 && two_sizes.at("#/b") == 2 && two_sizes.at("#/c") == 3,
          "a smaller size bucket starts below the larger bucket's style depths");
}

int main() {
  return grparse_test::run_test_main("heading-hierarchy-test", "ok", {
      verify_bookmarks_and_font_style,
      verify_font_style_within_a_size_bucket,
      verify_bookmark_matching_scales,
      verify_numbering_schemes,
      verify_numbering_depths,
      verify_section_words,
      verify_paper_levels,
      verify_numbering_without_title,
      verify_legacy_clustering,
      verify_heading_options,
      verify_font_sizes_win_when_complete,
      verify_document_title_merge_and_levels,
      verify_title_merge_shifts_spans_by_code_points,
      [] { verify_title_merge_keeps_what_is_said_about_a_line(""); },
      [] { verify_title_merge_keeps_what_is_said_about_a_line("  "); },
      verify_prose_headings_demoted,
      verify_producer_levels_win,
  });
}
