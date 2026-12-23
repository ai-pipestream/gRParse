// The chunkers' cases, run in this order. They are in tests/chunking/.

#include <cstdlib>
#include <exception>
#include <print>

#include "chunking/cases.h"
#include "support/check.h"

using namespace chunking_test;

namespace {

struct Case {
  const char* name;
  void (*run)();
};

const Case kCases[] = {
    {"determinism across runs and threads", verify_chunking_is_byte_identical_across_runs_and_threads},
    {"rich heading text from single child", verify_rich_heading_text_from_single_child},
    {"heading trail shadowing", verify_heading_trail_shadows_and_pops},
    {"list group consumption", verify_list_group_consumes_its_items},
    {"list item children", verify_list_items_carry_their_children},
    {"nesting depth cap", verify_deep_nesting_is_bounded},
    {"cut table reported with the chunks", verify_a_cut_table_is_reported_with_the_chunks},
    {"items without a chunk form", verify_items_without_a_chunk_form_are_counted},
    {"table serialization", verify_table_serialization_and_its_degradations},
    {"picture captions", verify_picture_chunks_carry_captions_only},
    {"footnotes chunk with their item", verify_footnotes_chunk_with_their_item},
    {"picture markdown images", verify_picture_chunks_emit_markdown_image_placeholder},
    {"shared caption claiming", verify_a_shared_caption_is_claimed_once},
    {"pages, items and offsets", verify_pages_items_and_offsets_propagate},
    {"text source metadata", verify_mixed_text_source_is_reported},
    {"chunk metadata is typed only", verify_chunk_metadata_is_typed_only},
    {"content layers", verify_non_body_layers_are_skipped},
    {"span contiguity", verify_chunk_spans_are_ordered_and_disjoint},
    {"wordish/1 counts", verify_wordish_token_counts},
    {"sentence/1 boundaries", verify_sentence_rule_boundaries},
    {"hybrid option validation", verify_hybrid_rejects_undecidable_options},
    {"hybrid peer merging", verify_hybrid_merges_only_equal_heading_trails},
    {"hybrid sentence splitting", verify_hybrid_splits_oversized_chunks},
    {"hybrid word and hard-cut fallback", verify_hybrid_falls_back_to_words_then_hard_cuts},
    {"hybrid heading budget", verify_hybrid_headings_count_against_the_budget},
    {"hybrid heading over budget", verify_hybrid_heading_over_budget_leaves_chunk_whole},
    {"hybrid table chunks under a heading respect max_tokens",
     verify_hybrid_table_chunks_under_a_heading_respect_max_tokens},
    {"hybrid offset narrowing", verify_split_pieces_narrow_offsets_only_when_exact},
    {"raw text option", verify_raw_text_mirrors_text_when_requested},
    {"hybrid digest", verify_hybrid_digest_reports_the_budget},
    {"chunk key", verify_chunk_key_names_bytes_options_build_rules_and_position},
    {"declared chunk language", verify_chunk_language_is_the_declared_one},
    {"form fields chunk their keys and values", verify_form_fields_chunk_their_keys_and_values},
    {"form fields outside the body layer do not chunk",
     verify_form_fields_outside_the_body_layer_do_not_chunk},
    {"derived offsets index the text export", verify_derived_offsets_index_the_text_export},
    {"overlay labels only matching rows", verify_overlay_labels_only_matching_rows},
    {"derived offsets key by arena position", verify_derived_offsets_key_by_arena_position},
};

}  // namespace

int main() {
  int failures = 0;
  for (const auto& [name, run] : kCases) {
    try {
      run();
      std::println("ok   {}", name);
    } catch (const std::exception& error) {
      std::println("FAIL {}: {}", name, error.what());
      ++failures;
    }
  }
  if (failures != 0) {
    std::println("{} chunking case(s) failed", failures);
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
