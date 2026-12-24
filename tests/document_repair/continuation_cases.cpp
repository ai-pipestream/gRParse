// Paragraphs a page or column break split, and the pass as a whole.

#include "cases.h"
#include "common.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "grparse/document_repair.h"
#include "support/check.h"

namespace document_repair_test {

using grparse_test::require_equal;

namespace {

// A body-level TextItem whose box is given edge by edge in the stated
// coordinate origin, the way a collector's provenance arrives.
std::string add_prose_box(docv1::Document* document, const std::string& text, int page,
                          double l, double t, double r, double b, docv1::CoordOrigin origin) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  auto* prov = base->add_prov();
  prov->set_page_no(page);
  auto* box = prov->mutable_bbox();
  box->set_l(l);
  box->set_t(t);
  box->set_r(r);
  box->set_b(b);
  box->set_coord_origin(origin);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

std::string add_list_item(docv1::Document* document, const std::string& text, int page,
                          double top, double bottom) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_list_item()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_LIST_ITEM);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

}  // namespace

void verify_continuation_merged_across_pages() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  add_section_header(&document, "Minutes", 1, 100.0, 120.0);
  const std::string head =
      add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
  add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
  const std::string later = add_prose(&document, "Next item.", 2, 200.0, 220.0);
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->add_comments()->set_ref(later);
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  auto* tail_base = document.mutable_texts(2)->mutable_text()->mutable_base();
  tail_base->add_source()->mutable_collector()->set_collector("pdf");
  (*tail_base->mutable_meta()->mutable_custom_fields())["font"].set_string_value("serif");
  auto* head_span = document.mutable_texts(1)->mutable_text()->mutable_base()->mutable_prov(0)->mutable_charspan();
  head_span->set_start(0);
  head_span->set_end(30);
  tail_base->mutable_prov(0)->mutable_charspan()->set_start(0);
  tail_base->mutable_prov(0)->mutable_charspan()->set_end(25);

  const int merged = grparse::merge_continuations(&document, {});
  require(merged == 1, "one continuation merges");
  require(document.texts_size() == 3, "the absorbed item leaves the arena");
  const auto& merged_base = base_at(document, head);
  require(merged_base.text() == "The committee decided that the budget would be approved.",
          "texts join with one space");
  require(merged_base.prov_size() == 2 && merged_base.prov(0).page_no() == 1 &&
              merged_base.prov(1).page_no() == 2,
          "the tail's provenance appends to the head's");
  require(merged_base.prov(0).charspan().end() == 30 && merged_base.prov(1).charspan().start() == 31 &&
              merged_base.prov(1).charspan().end() == 56,
          "the tail's charspan counts from the joined item's start");
  require(merged_base.source_size() == 1 && merged_base.source(0).collector().collector() == "pdf",
          "the tail's source carries over");
  require(merged_base.meta().custom_fields().at("font").string_value() == "serif",
          "the tail's custom fields carry over");
  require(refs_of(document.body()) ==
              std::vector<std::string>{"#/texts/0", "#/texts/1", "#/texts/2", "#/tables/0"},
          "the body tree is renumbered");
  require(base_at(document, "#/texts/2").text() == "Next item.",
          "the later item moved down one slot");
  require(document.tables(0).comments(0).ref() == "#/texts/2",
          "a reference into the later item follows the renumbering");
  require_tree_resolves(document);
}

void verify_continuation_applies_hyphen_rule() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head = add_prose(&document, "All the infor-", 1, 900.0, 920.0);
  add_prose(&document, "mation flows.", 2, 100.0, 120.0);
  const std::string compound_head = add_prose(&document, "It is well-", 2, 900.0, 920.0);
  add_prose(&document, "known here.", 3, 100.0, 120.0);
  (*document.mutable_pages())[3].set_page_no(3);
  (*document.mutable_pages())[3].mutable_size()->set_height(1000.0);
  require(grparse::merge_continuations(&document, {}) == 2, "both pairs merge");
  require(base_at(document, head).text() == "All the information flows.",
          "a hyphen at the break joins the word");
  require(base_at(document, "#/texts/1").text() == "It is well-known here.",
          "a known compound keeps its hyphen across the break");
}

// Across a page break a suspended hyphen keeps its hyphen and the two
// parts meet at a space; a word split whose tail spells a conjunction is
// joined.
void verify_continuation_keeps_suspended_hyphen() {
  docv1::Document document = base_document();
  add_pages(&document, 3);
  const std::string suspended = add_prose(&document, "We plan both short-", 1, 900.0, 920.0);
  add_prose(&document, "and long-term goals.", 2, 100.0, 120.0);
  const std::string split = add_prose(&document, "There were a thous-", 2, 900.0, 920.0);
  add_prose(&document, "and people there.", 3, 100.0, 120.0);
  require(grparse::merge_continuations(&document, {}) == 2, "both pairs merge");
  require(base_at(document, suspended).text() == "We plan both short- and long-term goals.",
          "a suspended hyphen keeps its hyphen across the break");
  require(base_at(document, "#/texts/1").text() == "There were a thousand people there.",
          "a word split across the break is joined");
}

// The tail's spans shift by code points, past the leading whitespace the
// join trimmed; and a survivor without a self_ref is named by its body
// reference, so references into the tail follow it there.
void verify_continuation_shifts_spans_by_code_points() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head = add_prose(&document, "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die", 1, 900.0, 920.0);
  add_prose(&document, "  weiteren Schritte folgen.", 2, 100.0, 120.0);
  auto* tail = document.mutable_texts(1)->mutable_text()->mutable_base();
  auto* span = tail->add_spans();
  span->mutable_range()->set_start(2);  // "weiteren"
  span->mutable_range()->set_end(10);
  document.mutable_texts(0)->mutable_text()->mutable_base()->clear_self_ref();
  tail->clear_self_ref();
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->add_comments()->set_ref("#/texts/1");
  document.mutable_body()->add_children()->set_ref("#/tables/0");

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const auto& merged = document.texts(0).text().base();
  require(merged.text() == "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die weiteren Schritte folgen.",
          "texts join with one space");
  require(merged.spans_size() == 1 && merged.spans(0).range().start() == 21 &&
              merged.spans(0).range().end() == 29,
          "the tail's span lands on its word in code points");
  require(document.tables(0).comments(0).ref() == head,
          "a reference into the tail follows it to the survivor's body reference");
}

// Provenance charspans measure code points from the item's start, as the
// inline spans do; a tail line's charspan follows its text into the merged
// item by the same shift.
void verify_continuation_shifts_charspans_by_code_points() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head =
      add_prose(&document, "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die", 1, 900.0, 920.0);
  add_prose(&document, "  weiteren Schritte folgen.", 2, 100.0, 120.0);
  auto* head_line = document.mutable_texts(0)->mutable_text()->mutable_base()->mutable_prov(0);
  head_line->mutable_charspan()->set_start(0);
  head_line->mutable_charspan()->set_end(20);
  auto* tail = document.mutable_texts(1)->mutable_text()->mutable_base();
  tail->mutable_prov(0)->mutable_charspan()->set_start(2);  // "weiteren Schritte folgen."
  tail->mutable_prov(0)->mutable_charspan()->set_end(27);
  tail->add_prov()->set_page_no(2);  // A box that is not tied to any letters.
  // And one that is tied to letters no text has.
  tail->add_prov()->mutable_charspan()->set_end(std::numeric_limits<int32_t>::max());

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const auto& merged = base_at(document, head);
  require(merged.text() == "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die weiteren Schritte folgen.",
          "texts join with one space");
  require(merged.prov_size() == 4, "the tail's provenance appends to the head's");
  require(merged.prov(0).charspan().start() == 0 && merged.prov(0).charspan().end() == 20,
          "the head's line keeps its charspan");
  require(merged.prov(1).charspan().start() == 21 && merged.prov(1).charspan().end() == 46,
          "the tail's line lands on its text in code points");
  require(!merged.prov(2).has_charspan(), "a place without a charspan stays without one");
  require(merged.prov(3).charspan().start() == 19 &&
              merged.prov(3).charspan().end() == std::numeric_limits<int32_t>::max(),
          "one that ends out of reach ends at the last number there is");
}

// Charspans count in what was read, which can have more letters than the
// text: a bullet, a space too many. Spans count in the text.
void verify_continuation_counts_charspans_in_what_was_read() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head = add_prose(&document, "The report has more infor-", 1, 900.0, 920.0);
  add_prose(&document, "mation on the web site", 2, 100.0, 120.0);
  const auto set = [&document](int index, const std::string& orig, std::pair<int, int> charspan,
                               std::pair<int, int> span) {
    auto* base = document.mutable_texts(index)->mutable_text()->mutable_base();
    base->set_orig(orig);
    base->mutable_prov(0)->mutable_charspan()->set_start(charspan.first);
    base->mutable_prov(0)->mutable_charspan()->set_end(charspan.second);
    auto* range = base->add_spans()->mutable_range();
    range->set_start(span.first);
    range->set_end(span.second);
  };
  set(0, "\u2022 The report has more infor-", {2, 28}, {20, 26});
  set(1, "mation  on the web site", {0, 23}, {0, 6});

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const auto& merged = base_at(document, head);
  require_equal(merged.orig(),
                std::string("\u2022 The report has more information  on the web site"),
                "what was read is joined too");
  const auto require_range = [](const docv1::IntSpan& range, int start, int end,
                                const std::string& what) {
    require(range.start() == start && range.end() == end, what);
  };
  require_range(merged.prov(0).charspan(), 2, 27, "the head's place loses the hyphen");
  require_range(merged.prov(1).charspan(), 27, 50, "the tail's place moves with what was read");
  require_range(merged.spans(0).range(), 20, 25, "the head's span loses the hyphen");
  require_range(merged.spans(1).range(), 25, 31, "the tail's span moves with the text");
}

// The hyphen that ends the head is no letter of the joined text when the join
// drops it, and then no place and no span of the head has it either.
void verify_continuation_takes_a_dropped_hyphen_from_places_and_spans() {
  // The charspans and the spans of the joined text, "from-to" each.
  const auto joined = [](const std::string& head_text, const std::string& tail_text) {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    const int end = static_cast<int>(head_text.size());
    const std::string head = add_prose(&document, head_text, 1, 900.0, 920.0);
    add_prose(&document, tail_text, 2, 100.0, 120.0);
    auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
    base->mutable_prov(0)->mutable_charspan()->set_end(end);
    for (const auto& [start, bold] : {std::pair{0, false}, {end - 1, true}, {end - 6, false}}) {
      auto* span = base->add_spans();
      span->mutable_range()->set_start(start);
      span->mutable_range()->set_end(end);
      span->mutable_formatting()->set_bold(bold);
    }
    auto* tail = document.mutable_texts(1)->mutable_text()->mutable_base();
    tail->mutable_prov(0)->mutable_charspan()->set_start(2);
    tail->mutable_prov(0)->mutable_charspan()->set_end(static_cast<int>(tail_text.size()));
    tail->add_spans()->mutable_range()->set_start(2);
    tail->mutable_spans(0)->mutable_range()->set_end(8);
    require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
    const auto& merged = base_at(document, head);
    std::string ranges = merged.text() + ":";
    const auto add = [&ranges](const docv1::IntSpan& range) {
      ranges += " " + std::to_string(range.start()) + "-" + std::to_string(range.end());
    };
    for (const auto& entry : merged.prov()) add(entry.charspan());
    ranges += ";";
    for (const auto& span : merged.spans()) add(span.range());
    return ranges;
  };
  require_equal(joined("The report has more infor-", "  mation on the web site"),
                "The report has more information on the web site: 0-25 25-47; 0-25 20-25 25-31",
                "a word cut in two");
  require_equal(joined("The plan covers the short-", "  and long-term costs"),
                "The plan covers the short- and long-term costs: "
                "0-26 27-46; 0-26 25-26 20-26 27-33",
                "a hyphen that stays");
}

// The item's own link is about all of its text. When only one half of a
// paragraph is a link, the joined one is not, and its words keep it.
void verify_continuation_keeps_a_link_on_its_own_words() {
  const std::string first = "https://example.invalid/first";
  const std::string second = "https://example.invalid/second";
  // The links of the joined text as "from-to address", then its own link. The
  // head may have links on some of its words already.
  struct Span {
    int start = 0;
    int end = 0;
    std::string to;
  };
  const auto joined = [](const std::string& head_link, const std::string& tail_link,
                         const std::vector<Span>& head_spans = {}) {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die ", 1, 900.0, 920.0);
    add_prose(&document, "  weiteren Schritte folgen.", 2, 100.0, 120.0);
    auto* head = document.mutable_texts(0)->mutable_text()->mutable_base();
    auto* tail = document.mutable_texts(1)->mutable_text()->mutable_base();
    if (!head_link.empty()) head->set_hyperlink(head_link);
    if (!tail_link.empty()) tail->set_hyperlink(tail_link);
    for (const Span& given : head_spans) {
      auto* span = head->add_spans();
      span->mutable_range()->set_start(given.start);
      span->mutable_range()->set_end(given.end);
      if (given.to.starts_with('#')) {
        span->mutable_target()->set_ref(given.to);
      } else if (!given.to.empty()) {
        span->set_hyperlink(given.to);
      }
    }
    require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
    std::string links;
    for (const auto& span : head->spans()) {
      links += std::to_string(span.range().start()) + "-" + std::to_string(span.range().end()) +
               " " + (span.has_target() ? span.target().ref() : span.hyperlink()) + ", ";
    }
    return links + (head->has_hyperlink() ? "all " + head->hyperlink() : "none");
  };
  require_equal(joined(first, ""), "0-20 " + first + ", none", "a link of the head");
  require_equal(joined("", first), "21-46 " + first + ", none", "a link of the tail");
  require_equal(joined(first, second), "0-20 " + first + ", 21-46 " + second + ", none",
                "two links");
  require_equal(joined(first, first), "all " + first, "one link of both");
  require_equal(joined(first, "", {{0, 20, first}}), "0-20 " + first + ", none",
                "a link its words have already");
  require_equal(joined(first, "", {{0, 19, first}}),
                "0-19 " + first + ", 19-20 " + first + ", none", "all but one letter have it");
  require_equal(joined(first, "", {{4, 11, second}}),
                "4-11 " + second + ", 0-3 " + first + ", 12-20 " + first + ", none",
                "a word that leads elsewhere");
  require_equal(joined(first, "", {{0, 3, "#/pages/2"}}),
                "0-3 #/pages/2, 4-20 " + first + ", none", "a word that leads to a page");
  require_equal(joined(first, "", {{0, 3, ""}}), "0-3 , 0-20 " + first + ", none",
                "a word that is only printed in another way");

  docv1::TextItemBase blank;
  blank.set_text("  ");
  blank.set_hyperlink(first);
  docv1::TextItemBase words;
  words.set_text("The office");
  const auto side_by_side = [](std::string_view head, std::string_view tail) {
    return std::string(head) + std::string(tail);
  };
  require_equal(grparse::join_texts(&blank, &words, side_by_side), int64_t{2},
                "the letters of the tail move behind the head");
  require(blank.spans().empty() && !blank.has_hyperlink(), "a text without words links none");
}

namespace {

// A two-page paragraph split at the page break: the head at the foot of
// page 1, its continuation at the top of page 2.
docv1::Document split_paragraph() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
  add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
  return document;
}

docv1::BaseMeta* meta_of(docv1::Document* document, int index) {
  return document->mutable_texts(index)->mutable_text()->mutable_base()->mutable_meta();
}

}  // namespace

// The typed meta an enrichment attached to the second half survives the
// merge: mentions and ranged alternatives move by the same shift as spans,
// keywords and topics join the head's without repeats.
void verify_continuation_carries_the_typed_meta_of_the_tail() {
  docv1::Document document = split_paragraph();
  docv1::BaseMeta* head_meta = meta_of(&document, 0);
  auto* committee = head_meta->mutable_entities()->add_mentions();
  committee->set_text("committee");
  committee->mutable_charspan()->set_start(4);
  committee->mutable_charspan()->set_end(13);
  head_meta->mutable_keywords()->add_values("committee");
  head_meta->mutable_keywords()->add_values("budget");
  head_meta->mutable_language()->set_code_raw("en");
  docv1::BaseMeta* tail_meta = meta_of(&document, 1);
  auto* budget = tail_meta->mutable_entities()->add_mentions();
  budget->set_text("budget");
  budget->set_label("TOPIC");
  budget->mutable_charspan()->set_start(0);
  budget->mutable_charspan()->set_end(6);
  tail_meta->mutable_entities()->add_mentions()->set_text("approval");
  tail_meta->mutable_keywords()->add_values("budget");
  tail_meta->mutable_keywords()->add_values("approval");
  tail_meta->mutable_topics()->add_values("finance");
  tail_meta->mutable_language()->set_code_raw("en");
  tail_meta->mutable_alternatives()->set_created_by("vlm");
  auto* reading = tail_meta->mutable_alternatives()->add_hypotheses();
  reading->set_text("budged");
  reading->mutable_range()->set_start(0);
  reading->mutable_range()->set_end(6);

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const docv1::BaseMeta& merged = document.texts(0).text().base().meta();
  require(merged.entities().mentions_size() == 3 &&
              merged.entities().mentions(0).text() == "committee" &&
              merged.entities().mentions(0).charspan().start() == 4 &&
              merged.entities().mentions(1).text() == "budget" &&
              merged.entities().mentions(1).label() == "TOPIC" &&
              merged.entities().mentions(1).charspan().start() == 31 &&
              merged.entities().mentions(1).charspan().end() == 37 &&
              merged.entities().mentions(2).text() == "approval" &&
              !merged.entities().mentions(2).has_charspan(),
          "the tail's mentions follow the head's, on their words in the joined text: " +
              merged.entities().ShortDebugString());
  require(std::vector<std::string>(merged.keywords().values().begin(),
                                   merged.keywords().values().end()) ==
              std::vector<std::string>{"committee", "budget", "approval"},
          "the tail's keywords join the head's once each: " +
              merged.keywords().ShortDebugString());
  require(merged.topics().values_size() == 1 && merged.topics().values(0) == "finance",
          "the tail's topics carry over: " + merged.topics().ShortDebugString());
  require(merged.alternatives().created_by() == "vlm" &&
              merged.alternatives().hypotheses_size() == 1 &&
              merged.alternatives().hypotheses(0).text() == "budged" &&
              merged.alternatives().hypotheses(0).range().start() == 31 &&
              merged.alternatives().hypotheses(0).range().end() == 37,
          "the tail's ranged alternative lands on its word in the joined text: " +
              merged.alternatives().ShortDebugString());
  require(merged.language().code_raw() == "en", "the language both halves share stays");
}

// A field that describes exactly one item's text (a summary, a language
// label, an alternative reading of the whole item) has no place on the
// joined paragraph unless the head says the same. Such a pair stays two
// items, as the collector sent them, rather than merge and lose the field.
void verify_continuation_whose_meta_cannot_be_carried_stays_apart() {
  const auto stays_apart = [](const std::string& what,
                              const std::function<void(docv1::Document*)>& annotate) {
    docv1::Document document = split_paragraph();
    annotate(&document);
    const docv1::Document before = document;
    require(grparse::merge_continuations(&document, {}) == 0,
            "a tail with " + what + " must not be absorbed");
    require(same(before, document), "a pair left apart for " + what + " is left untouched");
  };
  stays_apart("a summary of its own", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_summary()->set_text("The budget passes.");
  });
  stays_apart("a language label the head lacks", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_language()->set_code_raw("en");
  });
  stays_apart("a language label unlike the head's", [](docv1::Document* document) {
    meta_of(document, 0)->mutable_language()->set_code_raw("en");
    meta_of(document, 1)->mutable_language()->set_code_raw("de");
  });
  stays_apart("an alternative reading of the whole item", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_alternatives()->add_hypotheses()->set_text(
        "budget would be improved.");
  });
  stays_apart("alternatives from another engine than the head's", [](docv1::Document* document) {
    meta_of(document, 0)->mutable_alternatives()->set_created_by("engine-a");
    auto* tail = meta_of(document, 1)->mutable_alternatives();
    tail->set_created_by("engine-b");
    auto* reading = tail->add_hypotheses();
    reading->set_text("budged");
    reading->mutable_range()->set_end(6);
  });
}

namespace {

void set_column(docv1::Document* document, int index, double left, double right) {
  auto* box = document->mutable_texts(index)->mutable_text()->mutable_base()->mutable_prov(0)->mutable_bbox();
  box->set_l(left);
  box->set_r(right);
}

}  // namespace

void verify_continuation_merges_within_a_page() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string head = add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
  add_prose(&document, "sentence in column two.", 1, 100.0, 120.0);
  set_column(&document, 0, 60.0, 380.0);
  set_column(&document, 1, 420.0, 740.0);
  require(grparse::merge_continuations(&document, {}) == 1, "a column break merges");
  require(base_at(document, head).text() == "Column one ends mid sentence in column two.",
          "same-page neighbours join");
}

namespace {

// The live case: a paragraph cut mid-sentence at the foot of page 2 (a
// bottom-left box on a 612x792 page) followed on page 3 by a sub-figure
// caption the layout model emitted as the next body item.
constexpr const char* kLongParagraph =
    "Text generation is a discrete generation task, where the model must choose one token "
    "at every step and the diffusion process has to be defined over a discrete space, where t";

}  // namespace

void verify_next_page_caption_does_not_merge() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0, 60.6,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document, "b Regular reverse diffusion.", 3, 120.9, 684.8, 312.8, 669.9,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a sub-figure caption on the next page is not the rest of the sentence");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0, 60.6,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document, "regular reverse diffusion.", 3, 120.9, 684.8, 312.8, 669.9,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a short punctuated fragment after a long paragraph is caption-like");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    const std::string head = add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0,
                                           60.6, docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document,
                  "denotes the step index and the transition kernel is a categorical "
                  "distribution over the vocabulary.",
                  3, 108.0, 700.0, 504.0, 620.0, docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 1,
            "the genuine rest of the sentence on the next page still merges");
    require(base_at(document, head).text().ends_with("where t denotes the step index and the "
                                                     "transition kernel is a categorical "
                                                     "distribution over the vocabulary."),
            "the bottom-left boxes read as one paragraph");
  }
}

void verify_side_by_side_captions_do_not_merge() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "a Forward diffusion", 1, 500.0, 520.0);
    add_prose(&document, "b Regular reverse diffusion.", 1, 500.0, 520.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "two sub-figure captions sharing a row are not a column break");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "a Forward diffusion", 1, 500.0, 520.0);
    add_prose(&document, "regular reverse diffusion.", 1, 505.0, 525.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a same-row neighbour does not merge even when it starts with a word");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
    add_prose(&document, "b continues in column two.", 1, 100.0, 120.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a single-letter first token is an enumerator, not a continuation");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
    add_prose(&document, "sentence overlapping the first column.", 1, 100.0, 120.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 300.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "horizontal overlap with the head is not a column to its right");
  }
}

void verify_continuation_not_merged() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_prose(&document, "Budget was a separate matter.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "an uppercase start is a new paragraph");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The agenda covered", 1, 900.0, 920.0);
    add_list_item(&document, "budget approval", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0, "a list item never merges");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_section_header(&document, "Budget", 2, 50.0, 70.0);
    add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a section header between two paragraphs keeps them apart");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_prose(&document, "budget would be approved.", 3, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a paragraph two pages on is not a continuation");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The meeting closed.", 1, 900.0, 920.0);
    add_prose(&document, "any other business followed.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "terminal punctuation ends the paragraph");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "one", 1, 2.0, 12.0);
    add_prose(&document, "two", 2, 2.0, 12.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a paragraph that stopped in the upper half of its page did not run out of page");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "the first line", 1, 300.0, 320.0);
    add_prose(&document, "the second line below it", 1, 340.0, 360.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a lower neighbour in the same column is not a column break");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3);
    add_prose(&document, "line one", 1, 900.0, 920.0);
    add_prose(&document, "line two", 2, 900.0, 920.0);
    add_prose(&document, "line three", 3, 100.0, 120.0);
    grparse::RepairOptions options;
    options.maximum_continuation_merges = 1;
    require(grparse::merge_continuations(&document, options) == 1, "the cap bounds a pass");
    require(document.texts_size() == 2, "only the capped merge happened");
  }
}

void verify_pass_is_idempotent() {
  docv1::Document document = report_with_running_header();
  for (int page = 1; page <= 5; ++page) {
    add_prose(&document, std::to_string(page), page, 970.0, 990.0);
  }
  const std::string head = add_prose(&document, "Every infor-\nmation item was", 4, 800.0, 820.0);
  add_prose(&document, "carried over to the next page.", 5, 100.0, 120.0);
  const grparse::RepairReport first = grparse::repair_document(&document);
  require(first.furniture_demoted == 9, "four headers and five page numbers are demoted");
  require(first.paragraphs_merged == 1 && first.hyphens_rejoined == 1,
          "the continuation merges and the hyphen rejoins");
  require(base_at(document, head).text() ==
              "Every information item was carried over to the next page.",
          "the merged paragraph reads as prose");
  const docv1::Document once = document;
  const grparse::RepairReport second = grparse::repair_document(&document);
  require(!second.changed_anything(), "a second pass finds nothing");
  require(same(once, document), "a second pass changes nothing");
  require_tree_resolves(document);
}

void verify_totals_accumulate() {
  docv1::Document document = report_with_running_header();
  const grparse::RepairTotals before = grparse::repair_totals();
  grparse::RepairOptions options;
  const grparse::RepairReport report = grparse::run_repair_pass(&document, options);
  const grparse::RepairTotals after = grparse::repair_totals();
  require(after.furniture_demoted - before.furniture_demoted ==
              static_cast<uint64_t>(report.furniture_demoted),
          "the process-wide totals grow by the report");
  options.demote_running_furniture = false;
  docv1::Document untouched = report_with_running_header();
  require(!grparse::run_repair_pass(&untouched, options).changed_anything(),
          "a disabled repair does nothing");
}

}  // namespace document_repair_test
