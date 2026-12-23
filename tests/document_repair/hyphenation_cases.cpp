// Words a line break hyphenated.

#include "cases.h"
#include "common.h"

#include <string>
#include <vector>

#include "grparse/document_assembly.h"
#include "grparse/document_repair.h"
#include "support/check.h"

namespace document_repair_test {

void verify_hyphen_rejoin() {
  grparse::HyphenationCounts counts;
  require(grparse::rejoin_hyphenated_words("infor-\nmation", &counts) == "information",
          "a line-break hyphen inside a word is rejoined");
  require(grparse::rejoin_hyphenated_words("infor- mation", nullptr, true) == "information",
          "the single space a line join left counts as the break in joined lines");
  require(grparse::rejoin_hyphenated_words("infor- mation") == "infor- mation",
          "a single space is not a break in authored text");
  require(grparse::rejoin_hyphenated_words("short- and long-term") == "short- and long-term",
          "a suspended hyphen in authored prose stays");
  require(grparse::rejoin_hyphenated_words("short- and long-term", nullptr, true) ==
              "short- and long-term",
          "a suspended hyphen stays even where a space is a break");
  require(grparse::rejoin_hyphenated_words("pre- and post-war", nullptr, true) ==
              "pre- and post-war",
          "a suspended known prefix stays");
  require(grparse::rejoin_hyphenated_words("Vor-\nund Nachteile") == "Vor-\nund Nachteile",
          "a suspended hyphen at a line end stays");
  require(grparse::rejoin_hyphenated_words("pota-\nto") == "potato",
          "a conjunction-shaped tail closing the text is the rest of a word");
  require(grparse::rejoin_hyphenated_words("pre- or post-war", nullptr, true) ==
              "pre- or post-war",
          "a suspended hyphen before a hyphenated word stays");
  require(grparse::rejoin_hyphenated_words("tick-\net office") == "ticket office",
          "a word split whose tail spells a conjunction rejoins");
  require(grparse::rejoin_hyphenated_words("the col-\nor of it") == "the color of it",
          "a split \"or\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("a thous- and people", nullptr, true) ==
              "a thousand people",
          "a split \"and\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("mi-\nnor changes") == "minor changes",
          "a split \"nor\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("pota-\nto and") == "potato and",
          "a split \"to\" tail before another conjunction rejoins");
  require(grparse::rejoin_hyphenated_words("the hon-\nor The") == "the honor The",
          "a capitalized word after an English conjunction does not suspend");
  require(grparse::rejoin_hyphenated_words("well-\nknown") == "well-known",
          "a known compound keeps its hyphen");
  require(grparse::rejoin_hyphenated_words("self- aware", nullptr, true) == "self-aware",
          "self- keeps its hyphen before any letter");
  require(grparse::rejoin_hyphenated_words("re-\nenter") == "re-enter",
          "re- keeps its hyphen before a vowel");
  require(grparse::rejoin_hyphenated_words("re-\nmain") == "remain",
          "re- before a consonant is a broken word");
  require(grparse::rejoin_hyphenated_words("pre-\nvious") == "previous",
          "pre- before a consonant is a broken word");
  require(grparse::rejoin_hyphenated_words("Hong-\nKong") == "Hong-\nKong",
          "an uppercase second fragment is not rejoined");
  require(grparse::rejoin_hyphenated_words("42-\nyear") == "42-\nyear",
          "a numeric first fragment is not rejoined");
  require(grparse::rejoin_hyphenated_words("x - y") == "x - y",
          "a spaced dash is not a line-break hyphen");
  require(grparse::rejoin_hyphenated_words("end-\n") == "end-\n",
          "a hyphen with nothing after the break stays");
  require(grparse::rejoin_hyphenated_words("the hyper-\nt\xE2\x88\x92" "1 t t parameter") ==
              "the hyper-\nt\xE2\x88\x92" "1 t t parameter",
          "a one-letter tail token is a stray glyph line, not the rest of the word");
  require(grparse::rejoin_hyphenated_words("co-\nx2 rate") == "co-\nx2 rate",
          "a tail token with a digit is not a word");
  require(grparse::rejoin_hyphenated_words("infor-\nmation, and") == "information, and",
          "trailing punctuation on the tail token does not block the rejoin");
  require(grparse::rejoin_hyphenated_words("some-\nthing.") == "something.",
          "a tail word closing the sentence rejoins");
  require(grparse::rejoin_hyphenated_words("un-\ndo it") == "undo it",
          "a two-letter tail word is long enough");
  require(grparse::rejoin_hyphenated_words("exam\xC2\xAD\nple") == "example",
          "a soft hyphen on a line break joins the word");
  require(grparse::rejoin_hyphenated_words("soft\xC2\xADhyphen", &counts) == "softhyphen",
          "an inline soft hyphen is removed");
  require(counts.rejoined == 1 && counts.soft_hyphens_removed == 1,
          "counts accumulate across calls");

  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string prose =
      add_prose(&document, "The infor-\nmation was well-\nknown.", 1, 300.0, 320.0);
  const std::string header =
      add_section_header(&document, "Intro-\nduction", 1, 100.0, 120.0);
  const grparse::HyphenationCounts document_counts = grparse::rejoin_hyphenation(&document);
  require(document_counts.rejoined == 2, "both hyphens in the paragraph are visited");
  require(base_at(document, prose).text() == "The information was well-known.",
          "the paragraph reads as words");
  require(base_at(document, header).text() == "Intro-\nduction",
          "a section header is not prose and is left alone");
}

void verify_hyphen_rejoin_by_producer() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string joined = add_prose(&document, "The infor- mation flows.", 1, 100.0, 120.0);
  document.mutable_texts(0)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("pdf");
  const std::string authored = add_prose(&document, "Plan for infor- mation and short- and "
                                         "long-term goals.", 1, 200.0, 220.0);
  document.mutable_texts(1)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("docx");
  const std::string transcribed = add_prose(&document, "A tran- scribed line.", 1, 300.0, 320.0);
  document.mutable_texts(2)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("vlm-convert");
  const grparse::HyphenationCounts counts =
      grparse::rejoin_hyphenation(&document, grparse::RepairOptions{}.line_joined_collectors);
  require(counts.rejoined == 2, "only the line-joined collectors' items rejoin");
  require(base_at(document, joined).text() == "The information flows.",
          "a pdf item's space after a hyphen is a line join");
  require(base_at(document, authored).text() ==
              "Plan for infor- mation and short- and long-term goals.",
          "an authored item's spaced hyphens are text");
  require(base_at(document, transcribed).text() == "A transcribed line.",
          "a VLM transcription's space after a hyphen is a line join");
}

// grparse's own OCR and layout assembly joins a prose region's lines with
// one space, so a hyphen a scanned line ended on reaches the pass as
// "infor- mation": the default options rejoin it there too, and each
// member line's charspan follows the text.
void verify_hyphen_rejoin_in_cv_assembly() {
  grparse::OcrPage page{1000, 1000, {
      {"Scanned infor-", {{60, 100}, {700, 100}, {700, 120}, {60, 120}}, 0.9F},
      {"mation reads as one word.", {{60, 124}, {700, 124}, {700, 144}, {60, 144}}, 0.9F},
  }};
  page.regions = {{"text", 0.9F, 50, 90, 750, 150}};
  docv1::Document document = base_document();
  grparse::AssemblyCursor cursor;
  std::string plain_text;
  grparse::append_page_to_document(page, 1, &cursor, &document, &plain_text);
  require(document.texts_size() == 1, "one region, one item");
  const std::string ref = "#/texts/0";
  const auto& assembled = base_at(document, ref);
  require(assembled.text() == "Scanned infor- mation reads as one word.",
          "assembly joins the region's lines with one space");
  require(assembled.source_size() == 1 && assembled.source(0).collector().collector() == "grparse",
          "the item names the grparse collector");

  const grparse::RepairReport report = grparse::repair_document(&document);
  require(report.hyphens_rejoined == 1, "the scanned line-break hyphen rejoins");
  const auto& repaired = base_at(document, ref);
  require(repaired.text() == "Scanned information reads as one word.",
          "the paragraph reads as words");
  require(repaired.prov_size() == 2 && repaired.prov(0).charspan().end() == 13 &&
              repaired.prov(1).charspan().start() == 13 &&
              repaired.prov(1).charspan().end() == 38,
          "the member charspans meet at the joined word");
}

void verify_hyphen_rejoin_moves_spans() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  // "\xC3\xBC" is one code point: span ranges count code points, not bytes.
  const std::string ref =
      add_prose(&document, "\xC3\xBC infor-\nmation and exam\xC2\xADple link", 1, 100.0, 120.0);
  auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
  auto* link = base->add_spans();
  link->mutable_range()->set_start(29);  // "link"
  link->mutable_range()->set_end(33);
  link->set_hyperlink("https://example.com/");
  auto* word = base->add_spans();
  word->mutable_range()->set_start(2);  // "infor-\nmation"
  word->mutable_range()->set_end(15);
  base->mutable_prov(0)->mutable_charspan()->set_start(0);
  base->mutable_prov(0)->mutable_charspan()->set_end(33);
  const grparse::HyphenationCounts counts = grparse::rejoin_hyphenation(&document);
  require(counts.rejoined == 1 && counts.soft_hyphens_removed == 1, "both repairs apply");
  const auto& repaired = base_at(document, ref);
  require(repaired.text() == "\xC3\xBC information and example link", "the text is repaired");
  require(repaired.spans(0).range().start() == 26 && repaired.spans(0).range().end() == 30,
          "a span after the removals moves left by what was removed");
  require(repaired.spans(1).range().start() == 2 && repaired.spans(1).range().end() == 13,
          "a span around a rejoin shrinks to the joined word");
  require(repaired.prov(0).charspan().start() == 0 && repaired.prov(0).charspan().end() == 30,
          "the charspan covers the repaired text");
}

// Many rejoins in one item, with a multi-byte character before each: the
// removed runs come back in code points, and every span still lands on its
// word after the remap.
void verify_hyphen_rejoin_remaps_many_runs() {
  constexpr int kWords = 2000;
  // "\xC3\xA9 wo-\nrd " is 9 code points; "wo-\nrd" starts at 2 within it.
  constexpr int kChunk = 9;
  std::string text;
  for (int index = 0; index < kWords; ++index) text += "\xC3\xA9 wo-\nrd ";
  std::vector<grparse::RemovedRun> removed;
  const std::string repaired = grparse::rejoin_hyphenated_words(text, nullptr, false, &removed);
  require(removed.size() == static_cast<size_t>(kWords), "one removed run per rejoin");
  require(removed[1].start == kChunk + 4 && removed[1].end == kChunk + 6,
          "a removed run is measured in code points");

  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string ref = add_prose(&document, text, 1, 100.0, 120.0);
  auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
  for (int index = 0; index < kWords; ++index) {
    auto* range = base->add_spans()->mutable_range();
    range->set_start(index * kChunk + 2);
    range->set_end(index * kChunk + 8);
  }
  require(grparse::rejoin_hyphenation(&document).rejoined == kWords, "every word rejoins");
  const auto& result = base_at(document, ref);
  require(result.text() == repaired, "the item matches the string repair");
  // "\xC3\xA9 word " is 7 code points.
  for (int index = 0; index < kWords; ++index) {
    const auto& range = result.spans(index).range();
    require(range.start() == index * 7 + 2 && range.end() == index * 7 + 6,
            "span " + std::to_string(index) + " lands on its word");
  }
}

}  // namespace document_repair_test

