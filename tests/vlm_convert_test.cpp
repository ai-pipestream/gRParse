//
// The cases are in tests/vlm_convert/; this file runs them, in this order.

#include "vlm_convert/cases.h"
#include "support/check.h"

using namespace vlm_convert_test;

int main() {
  return grparse_test::run_test_main("vlm-convert-test", "all checks passed", {
      verify_page_fragment_is_moved_out_of_its_event,
      verify_apply_maps_granite_docling_and_raw_api_url,
      verify_response_formats_cover_docling_and_reach_the_collector,
      verify_section_header_levels_normalize_like_docling,
      verify_raw_heading_formats_normalize_the_converted_document,
      verify_vlm_stop_reason_classifies_like_docling,
      verify_type_generation_stop_reasons_walks_the_document,
      verify_repetition_stop_reason_is_apart_from_the_streaming_flag,
      verify_no_map_in_document_reaches_a_generation_source,
      verify_convert_rasters_dials_and_merges,
      verify_a_repetition_stop_merges_typed_and_reported,
      verify_missing_target_is_failed_precondition,
      verify_abort_cancels_the_stream,
      verify_cancel_and_deadline_stop_before_rendering,
      verify_cancel_after_upload_ends_the_read,
      verify_answers_are_read_while_pages_go_out,
      verify_a_stream_without_its_trailer_is_not_a_finished_convert,
      verify_sent_pages_without_an_answer_are_reported_by_page,
      verify_trailer_counts_are_reconciled_with_what_arrived,
      verify_raw_page_text_is_kept_and_typed,
      verify_an_oversized_page_fails_alone_and_typed,
      verify_an_answer_for_no_sent_page_is_refused,
      verify_cancel_reaches_a_stalled_render,
      verify_cancel_reaches_a_hung_open,
      verify_endpoints_lazy_channel,
      verify_granite_v2_and_doclang_tasks_reach_the_peer,
      verify_a_page_with_an_invalid_table_cell_fails_that_page,
      verify_leg_budget_scales_with_the_page_span,
      verify_a_slow_serial_peer_fits_its_page_budget,
      verify_a_timed_out_leg_names_the_limit_that_ended_it,
  });
}
