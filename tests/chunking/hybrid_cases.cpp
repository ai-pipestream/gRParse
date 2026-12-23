// The hybrid chunker: its options, joining and splitting under a token budget.

#include "cases.h"
#include "common.h"

#include <format>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../../src/chunking/chunker.h"
#include "../../src/chunking/sentence_rules.h"
#include "../../src/chunking/token_counter.h"
#include "support/check.h"

namespace chunking_test {

void verify_hybrid_rejects_undecidable_options() {
  parsev1::HybridChunkerOptions missing;
  const grpc::Status no_budget = validate_hybrid_options(missing);
  require(no_budget.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "a hybrid request without a budget must be rejected");
  require(no_budget.error_message().contains("max_tokens"),
          "the rejection names the missing field: " + no_budget.error_message());

  parsev1::HybridChunkerOptions zero = hybrid_options(0);
  require(validate_hybrid_options(zero).error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "a non-positive budget must be rejected");

  parsev1::HybridChunkerOptions foreign = hybrid_options(64);
  foreign.set_tokenizer("bert-base-uncased");
  const grpc::Status unknown = validate_hybrid_options(foreign);
  require(unknown.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "an unknown tokenizer must be rejected");
  require(unknown.error_message().contains("wordish/1"),
          "the rejection lists the supported tokenizers: " + unknown.error_message());

  parsev1::HybridChunkerOptions accepted = hybrid_options(64);
  accepted.set_tokenizer("wordish/1");
  require(validate_hybrid_options(accepted).ok(), "the implemented tokenizer is accepted");
}

void verify_hybrid_merges_only_equal_heading_trails() {
  docv1::Document document = new_document();
  add_section(&document, "Alpha", 1);
  add_paragraph(&document, "one two");
  add_paragraph(&document, "three four");
  add_section(&document, "Beta", 1);
  add_paragraph(&document, "five six");

  const auto merged = run_hybrid(document, {}, hybrid_options(64), "d.pdf");
  require_eq(static_cast<int>(merged.size()), 2, "peers under one trail merge into one chunk");
  require_eq(merged.front().text(), "one two\nthree four", "merged peers join with a newline");
  require(headings_of(merged.front()) == std::vector<std::string>({"Alpha"}),
          "the merged chunk keeps the shared trail");
  require_eq(merged.back().text(), "five six", "a different trail always breaks the run");
  require_eq(merged.front().rules_digest(),
             "grparse-hybrid/2;tok=wordish/1;sent=sentence/1;max_tokens=64;merge_peers=true",
             "the hybrid digest spells out every boundary input");

  // The budget, not the trail, is what stops a merge here.
  const auto tight = run_hybrid(document, {}, hybrid_options(4), "d.pdf");
  require_eq(static_cast<int>(tight.size()), 3, "a budget that fits no peer merges nothing");

  parsev1::HybridChunkerOptions no_merge = hybrid_options(64);
  no_merge.set_merge_peers(false);
  const auto unmerged = run_hybrid(document, {}, no_merge, "d.pdf");
  require_eq(static_cast<int>(unmerged.size()), 3, "merge_peers false keeps peers apart");
  require(unmerged.front().rules_digest().contains("merge_peers=false"),
          "the digest records the merge decision");
}

void verify_hybrid_splits_oversized_chunks() {
  docv1::Document document = new_document();
  add_paragraph(&document,
                "Alpha beta gamma delta. Epsilon zeta eta theta. Iota kappa lambda mu.");
  const auto chunks = run_hybrid(document, {}, hybrid_options(5), "d.pdf");
  require_eq(static_cast<int>(chunks.size()), 3, "one sentence per chunk at this budget");
  require_eq(chunks[0].text(), "Alpha beta gamma delta.", "the first sentence packs alone");
  require_eq(chunks[1].text(), "Epsilon zeta eta theta.", "the second sentence packs alone");
  require_eq(chunks[2].text(), "Iota kappa lambda mu.", "the last sentence packs alone");
  for (const auto& chunk : chunks) {
    require_eq(chunk.num_tokens(), count_tokens(chunk.text()),
               "num_tokens counts the contextualized text");
    require(chunk.num_tokens() <= 5, "no piece exceeds the budget");
  }

  // Two sentences fit together, the third does not.
  const auto packed = run_hybrid(document, {}, hybrid_options(11), "d.pdf");
  require_eq(static_cast<int>(packed.size()), 2, "greedy packing fills to the budget");
  require_eq(packed[0].text(), "Alpha beta gamma delta. Epsilon zeta eta theta.",
             "packed sentences keep their original spacing");
}

void verify_hybrid_falls_back_to_words_then_hard_cuts() {
  docv1::Document words = new_document();
  add_paragraph(&words, "alpha beta gamma delta epsilon zeta");
  const auto word_chunks = run_hybrid(words, {}, hybrid_options(2), "d.pdf");
  require_eq(static_cast<int>(word_chunks.size()), 3,
             "a sentence over budget splits at word boundaries");
  require_eq(word_chunks[0].text(), "alpha beta", "words pack greedily");
  require_eq(word_chunks[2].text(), "epsilon zeta", "the tail keeps its words");

  docv1::Document glued = new_document();
  add_paragraph(&glued, "a,b,c,d,e,f,g");
  const auto cut = run_hybrid(glued, {}, hybrid_options(4), "d.pdf");
  require_eq(static_cast<int>(cut.size()), 4,
             "a single word over budget hard-cuts at the code point limit");
  require_eq(cut[0].text(), "a,b,", "the cut is by code point count");
  require_eq(cut[3].text(), "g", "the remainder is the last piece");
  for (const auto& chunk : cut) require(chunk.num_tokens() <= 4, "a hard cut respects the budget");
}

void verify_hybrid_headings_count_against_the_budget() {
  docv1::Document document = new_document();
  add_section(&document, "Heading words here", 1);
  add_paragraph(&document, "alpha beta gamma delta.");
  const auto chunks = run_hybrid(document, {}, hybrid_options(6), "d.pdf");
  require(chunks.size() >= 2, "the heading block eats into the budget");
  for (const auto& chunk : chunks) {
    require(headings_of(chunk) == std::vector<std::string>({"Heading words here"}),
            "split pieces keep the trail");
    require_eq(chunk.num_tokens(), count_tokens("Heading words here\n" + chunk.text()),
               "num_tokens is the contextualized count");
  }
}

// A heading trail that alone reaches the budget leaves its chunk whole
// rather than cut into 1-token pieces that are each still over budget.
void verify_hybrid_heading_over_budget_leaves_chunk_whole() {
  docv1::Document document = new_document();
  add_section(&document, "a very long run on heading of many words", 1);
  add_paragraph(&document, "alpha beta gamma delta epsilon zeta eta theta.");
  const auto chunks = run_hybrid(document, {}, hybrid_options(4), "d.pdf");
  require_eq(static_cast<int>(chunks.size()), 1, "the chunk is not exploded");
  require_eq(chunks[0].text(), "alpha beta gamma delta epsilon zeta eta theta.",
             "the text goes out whole");
  require(chunks[0].rules_digest().starts_with("grparse-hybrid/2;"),
          "the hybrid rules moved to hybrid/2");
}

// docling-core #690: a table chunk under a heading never exceeds max_tokens
// once the heading trail is added back. Swept over budgets from just above
// the heading's own cost; markdown and triplet serializations both.
void verify_hybrid_table_chunks_under_a_heading_respect_max_tokens() {
  docv1::Document document = new_document();
  add_section(&document, "Quarterly results by region", 1);
  std::vector<std::vector<Cell>> rows{{{"Region", true}, {"Quarter", true}, {"Revenue", true}}};
  for (int row = 0; row < 12; ++row) {
    rows.push_back({{"Region " + std::to_string(row)}, {"Q" + std::to_string(row % 4 + 1)},
                    {std::to_string(1000 + row * 37) + " units"}});
  }
  add_table(&document, rows);
  const int heading_cost = count_tokens("Quarterly results by region\n");
  for (const bool markdown : {true, false}) {
    for (int max_tokens = heading_cost + 1; max_tokens <= heading_cost + 40; ++max_tokens) {
      auto options = hybrid_options(max_tokens);
      options.set_use_markdown_tables(markdown);
      const auto chunks = run_hybrid(document, {}, options, "t.pdf");
      for (const auto& chunk : chunks) {
        require_eq(chunk.num_tokens(),
                   count_tokens("Quarterly results by region\n" + chunk.text()),
                   "num_tokens is the contextualized count");
        require(chunk.num_tokens() <= max_tokens,
                std::format("{} table chunk over budget: {} > {}", markdown ? "markdown" : "triplet",
                            chunk.num_tokens(), max_tokens));
      }
    }
  }
}

void verify_split_pieces_narrow_offsets_only_when_exact() {
  docv1::Document document = new_document();
  const std::string ref = add_paragraph(&document, "Alpha beta. Gamma delta.", 1);
  OffsetTable offsets;
  offsets[ref] = OffsetEntry{100, 124, parsev1::TEXT_SOURCE_OCR};
  const auto chunks = run_hybrid(document, offsets, hybrid_options(3), "d.pdf");
  require_eq(static_cast<int>(chunks.size()), 2, "the paragraph splits in two");
  require_eq(static_cast<int>(chunks[0].start_offset()), 100, "the first piece starts at the item");
  require_eq(static_cast<int>(chunks[0].end_offset()), 111, "the first piece ends at its own text");
  require_eq(static_cast<int>(chunks[1].start_offset()), 112, "the second piece follows");
  require_eq(static_cast<int>(chunks[1].end_offset()), 124, "the second piece ends at the item");

  // A chunk whose text is not one entry's text verbatim cannot be narrowed.
  docv1::Document listed = new_document();
  std::vector<std::string> items;
  add_list(&listed, false, {"Alpha beta gamma.", "Delta epsilon zeta."}, 1, &items);
  OffsetTable list_offsets;
  list_offsets[items.at(0)] = OffsetEntry{0, 17, parsev1::TEXT_SOURCE_OCR};
  list_offsets[items.at(1)] = OffsetEntry{18, 37, parsev1::TEXT_SOURCE_OCR};
  const auto list_chunks = run_hybrid(listed, list_offsets, hybrid_options(4), "d.pdf");
  require(list_chunks.size() >= 2, "the list chunk splits");
  for (const auto& chunk : list_chunks) {
    require(!chunk.has_start_offset(),
            "a split piece of a serialized chunk reports no span");
  }
}

void verify_raw_text_mirrors_text_when_requested() {
  docv1::Document document = new_document();
  add_paragraph(&document, "alpha beta");
  const auto plain = chunk_hierarchical(document, {}, {}, "d.pdf");
  require(!plain.front().has_raw_text(), "raw_text stays unset by default");
  ChunkOptions with_raw;
  with_raw.include_raw_text = true;
  const auto raw = chunk_hierarchical(document, {}, with_raw, "d.pdf");
  require(raw.front().has_raw_text() && raw.front().raw_text() == raw.front().text(),
          "include_raw_text repeats the chunk text");
  require_eq(raw.front().filename(), "d.pdf", "every chunk names its source file");
}

void verify_hybrid_digest_reports_the_budget() {
  require_eq(hybrid_rules_digest(512, true),
             "grparse-hybrid/2;tok=wordish/1;sent=sentence/1;max_tokens=512;merge_peers=true",
             "the hybrid digest string is fixed");
  require_eq(hybrid_rules_digest(8, false),
             "grparse-hybrid/2;tok=wordish/1;sent=sentence/1;max_tokens=8;merge_peers=false",
             "the hybrid digest string is fixed");
}

void verify_sentence_rule_boundaries() {
  const auto spans = [](const std::string& text) {
    const auto points = grparse::chunking::decode_utf8(text);
    std::vector<std::string> parts;
    for (const auto& span : grparse::chunking::split_sentences(points)) {
      parts.push_back(grparse::chunking::encode_utf8(points.data() + span.begin,
                                                     points.data() + span.end));
    }
    return parts;
  };
  require(spans("One. Two.") == std::vector<std::string>({"One. ", "Two."}),
          "a terminator followed by space ends a sentence");
  require(spans("He said \"go.\" She left.") ==
              std::vector<std::string>({"He said \"go.\" ", "She left."}),
          "closing quotes ride with the terminator");
  require(spans("3.14 is pi.") == std::vector<std::string>({"3.14 is pi."}),
          "a terminator glued to more text is not a boundary");
  require(spans("Dr. Who") == std::vector<std::string>({"Dr. ", "Who"}),
          "abbreviations split by design");
  require(spans("no terminator here") == std::vector<std::string>({"no terminator here"}),
          "text with no terminator is one sentence");
}

}  // namespace chunking_test

