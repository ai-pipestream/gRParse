// Proves the post-merge repair pass on hand-built Documents: running
// headers and page numbers demoted to furniture while section headers and
// single-page documents are left alone, line-break hyphenation rejoined
// with known compounds kept and soft hyphens dropped, paragraphs a page
// break split merged with provenance appended and every reference
// renumbered, the cases that must not merge, and idempotence of the whole
// pass.
//
// The cases are in tests/document_repair/; this file runs them, in this order.

#include "document_repair/cases.h"
#include "support/check.h"

using namespace document_repair_test;

int main() {
  return grparse_test::run_test_main("document-repair-test", "ok", {
      verify_running_header_demoted,
      verify_page_numbers_demoted,
      verify_section_header_in_band_not_demoted,
      verify_page_spanning_paragraph_not_demoted,
      verify_top_text_block_not_demoted,
      verify_single_page_untouched,
      verify_normalization_and_page_number_shapes,
      verify_reference_years_are_not_page_numbers,
      verify_hyphen_rejoin,
      verify_hyphen_rejoin_by_producer,
      verify_hyphen_rejoin_in_cv_assembly,
      verify_hyphen_rejoin_moves_spans,
      verify_hyphen_rejoin_remaps_many_runs,
      verify_continuation_merged_across_pages,
      verify_continuation_applies_hyphen_rule,
      verify_continuation_keeps_suspended_hyphen,
      verify_continuation_shifts_spans_by_code_points,
      verify_continuation_shifts_charspans_by_code_points,
      verify_continuation_keeps_a_link_on_its_own_words,
      verify_continuation_counts_charspans_in_what_was_read,
      verify_continuation_takes_a_dropped_hyphen_from_places_and_spans,
      verify_continuation_carries_the_typed_meta_of_the_tail,
      verify_continuation_whose_meta_cannot_be_carried_stays_apart,
      verify_continuation_merges_within_a_page,
      verify_side_by_side_captions_do_not_merge,
      verify_next_page_caption_does_not_merge,
      verify_continuation_not_merged,
      verify_pass_is_idempotent,
      verify_totals_accumulate,
  });
}
