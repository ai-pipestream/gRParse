#pragma once

// Every case of document-repair-test, by the file that holds it.
// tests/document_repair_test.cpp runs them in one process, in its order.

namespace document_repair_test {

// furniture_cases.cpp
void verify_running_header_demoted();
void verify_page_numbers_demoted();
void verify_section_header_in_band_not_demoted();
void verify_page_spanning_paragraph_not_demoted();
void verify_top_text_block_not_demoted();
void verify_single_page_untouched();
void verify_normalization_and_page_number_shapes();
void verify_reference_years_are_not_page_numbers();

// hyphenation_cases.cpp
void verify_hyphen_rejoin();
void verify_hyphen_rejoin_by_producer();
void verify_hyphen_rejoin_in_cv_assembly();
void verify_hyphen_rejoin_moves_spans();
void verify_hyphen_rejoin_remaps_many_runs();

// continuation_cases.cpp
void verify_continuation_merged_across_pages();
void verify_continuation_applies_hyphen_rule();
void verify_continuation_keeps_suspended_hyphen();
void verify_continuation_shifts_spans_by_code_points();
void verify_continuation_shifts_charspans_by_code_points();
void verify_continuation_keeps_a_link_on_its_own_words();
void verify_continuation_counts_charspans_in_what_was_read();
void verify_continuation_takes_a_dropped_hyphen_from_places_and_spans();
void verify_continuation_carries_the_typed_meta_of_the_tail();
void verify_continuation_whose_meta_cannot_be_carried_stays_apart();
void verify_continuation_merges_within_a_page();
void verify_next_page_caption_does_not_merge();
void verify_side_by_side_captions_do_not_merge();
void verify_continuation_not_merged();
void verify_pass_is_idempotent();
void verify_totals_accumulate();

}  // namespace document_repair_test
