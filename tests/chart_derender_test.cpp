// Proves the chart derender leg against an in-process fake EnrichService:
// candidate selection (verdict, pixels, no office charts), the request
// shape on the wire (options first, crops, then the completing chunk), the
// fold (typed annotation, meta created_by, GenerationSource), the counters,
// the skip and empty-table paths, the deadline path, an unreachable peer,
// and the off-by-default path in which nothing is dialed.
//
// The cases are in tests/chart_derender/; this file runs them, in this order.

#include <cstdlib>

#include "chart_derender/cases.h"
#include "support/check.h"

using namespace chart_derender_test;

int main() {
  // The data log on, so the header-value check covers its lines too.
  setenv("GRPARSE_DATA_LOG", "on", 1);
  return grparse_test::run_test_main("chart-derender-test", "all checks passed", {
      verify_candidates_need_a_chart_verdict_pixels_and_no_typed_table,
      verify_fold_attributes_the_table_to_the_model,
      verify_fold_picture_description_and_code,
      verify_leg_dials_folds_and_counts,
      verify_picture_description_engine_fields_reach_enrich,
      verify_picture_description_class_filters,
      verify_cancel_hook_ends_the_leg,
      verify_answers_are_read_while_images_go_out,
      verify_skip_events_and_empty_tables_count_as_skipped,
      verify_deadline_bounds_the_leg_and_is_an_error,
      verify_an_item_the_peer_timed_out_is_an_error,
      verify_the_first_item_timeout_ends_the_leg,
      verify_unreachable_peer_is_a_warning,
      verify_duplicate_tables_fold_once_and_never_go_negative,
      verify_fold_lands_on_a_picture_without_self_ref,
      verify_off_by_default_dials_nothing,
      verify_chart_outputs_reach_enrich_and_fold_into_meta,
      verify_one_failed_output_keeps_the_others,
      verify_summary_and_code_fold_once,
      verify_picture_description_api_call_reaches_enrich,
      verify_code_formula_options_reach_enrich_typed,
      verify_unapplied_annotations_are_typed_warnings,
      verify_crops_the_peer_could_not_place_are_reported,
      verify_a_text_only_rewrite_is_said_on_the_item,
      verify_the_trailer_is_reconciled_with_the_events,
      verify_a_failed_item_named_by_a_skip_is_one_failure,
      verify_undecodable_inline_pixels_are_reported,
      verify_repetition_truncation_folds_typed,
      verify_item_crops_reach_enrich_with_code_formula_jobs,
  });
}
