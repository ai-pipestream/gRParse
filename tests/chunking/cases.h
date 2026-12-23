#pragma once

// Every case of chunking-test, by the file that holds it.
// tests/chunking_test.cpp runs them in one process, in its order.

namespace chunking_test {

// walk_cases.cpp
void verify_chunking_is_byte_identical_across_runs_and_threads();
void verify_rich_heading_text_from_single_child();
void verify_heading_trail_shadows_and_pops();
void verify_list_group_consumes_its_items();
void verify_pages_items_and_offsets_propagate();
void verify_mixed_text_source_is_reported();
void verify_non_body_layers_are_skipped();
void verify_chunk_spans_are_ordered_and_disjoint();
void verify_wordish_token_counts();
void verify_list_items_carry_their_children();
void verify_deep_nesting_is_bounded();
void verify_items_without_a_chunk_form_are_counted();

// item_cases.cpp
void verify_table_serialization_and_its_degradations();
void verify_picture_chunks_carry_captions_only();
void verify_footnotes_chunk_with_their_item();
void verify_picture_chunks_emit_markdown_image_placeholder();
void verify_a_shared_caption_is_claimed_once();
void verify_a_cut_table_is_reported_with_the_chunks();

// hybrid_cases.cpp
void verify_hybrid_rejects_undecidable_options();
void verify_hybrid_merges_only_equal_heading_trails();
void verify_hybrid_splits_oversized_chunks();
void verify_hybrid_falls_back_to_words_then_hard_cuts();
void verify_hybrid_headings_count_against_the_budget();
void verify_hybrid_heading_over_budget_leaves_chunk_whole();
void verify_hybrid_table_chunks_under_a_heading_respect_max_tokens();
void verify_split_pieces_narrow_offsets_only_when_exact();
void verify_raw_text_mirrors_text_when_requested();
void verify_hybrid_digest_reports_the_budget();
void verify_sentence_rule_boundaries();

// metadata_cases.cpp
void verify_chunk_key_names_bytes_options_build_rules_and_position();
void verify_chunk_metadata_is_typed_only();
void verify_chunk_language_is_the_declared_one();
void verify_form_fields_chunk_their_keys_and_values();
void verify_form_fields_outside_the_body_layer_do_not_chunk();
void verify_derived_offsets_index_the_text_export();
void verify_overlay_labels_only_matching_rows();
void verify_derived_offsets_key_by_arena_position();

}  // namespace chunking_test
