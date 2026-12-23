#pragma once

// Every case of chart-derender-test, by the file that holds it.
// tests/chart_derender_test.cpp runs them in one process, in its order.

namespace chart_derender_test {

// candidate_cases.cpp
void verify_candidates_need_a_chart_verdict_pixels_and_no_typed_table();
void verify_picture_description_engine_fields_reach_enrich();
void verify_picture_description_class_filters();
void verify_picture_description_api_call_reaches_enrich();
void verify_chart_outputs_reach_enrich_and_fold_into_meta();
void verify_off_by_default_dials_nothing();
void verify_code_formula_options_reach_enrich_typed();
void verify_item_crops_reach_enrich_with_code_formula_jobs();
void verify_undecodable_inline_pixels_are_reported();

// fold_cases.cpp
void verify_fold_attributes_the_table_to_the_model();
void verify_fold_picture_description_and_code();
void verify_leg_dials_folds_and_counts();
void verify_duplicate_tables_fold_once_and_never_go_negative();
void verify_fold_lands_on_a_picture_without_self_ref();
void verify_one_failed_output_keeps_the_others();
void verify_summary_and_code_fold_once();
void verify_repetition_truncation_folds_typed();

// failure_cases.cpp
void verify_skip_events_and_empty_tables_count_as_skipped();
void verify_an_item_the_peer_timed_out_is_an_error();
void verify_the_first_item_timeout_ends_the_leg();
void verify_deadline_bounds_the_leg_and_is_an_error();
void verify_cancel_hook_ends_the_leg();
void verify_answers_are_read_while_images_go_out();
void verify_unreachable_peer_is_a_warning();
void verify_unapplied_annotations_are_typed_warnings();
void verify_crops_the_peer_could_not_place_are_reported();
void verify_a_text_only_rewrite_is_said_on_the_item();
void verify_the_trailer_is_reconciled_with_the_events();
void verify_a_failed_item_named_by_a_skip_is_one_failure();

}  // namespace chart_derender_test
