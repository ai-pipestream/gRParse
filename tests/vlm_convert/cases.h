#pragma once

// Every case of vlm-convert-test, by the file that holds it.
// tests/vlm_convert_test.cpp runs them in one process, in its order.

namespace vlm_convert_test {

// mapping_cases.cpp
void verify_apply_maps_granite_docling_and_raw_api_url();
void verify_response_formats_cover_docling_and_reach_the_collector();
void verify_convert_rasters_dials_and_merges();
void verify_section_header_levels_normalize_like_docling();
void verify_raw_heading_formats_normalize_the_converted_document();
void verify_vlm_stop_reason_classifies_like_docling();
void verify_page_fragment_is_moved_out_of_its_event();
void verify_type_generation_stop_reasons_walks_the_document();
void verify_repetition_stop_reason_is_apart_from_the_streaming_flag();
void verify_no_map_in_document_reaches_a_generation_source();
void verify_missing_target_is_failed_precondition();
void verify_endpoints_lazy_channel();
void verify_granite_v2_and_doclang_tasks_reach_the_peer();

// stream_cases.cpp
void verify_answers_are_read_while_pages_go_out();
void verify_a_stream_without_its_trailer_is_not_a_finished_convert();
void verify_sent_pages_without_an_answer_are_reported_by_page();
void verify_trailer_counts_are_reconciled_with_what_arrived();
void verify_raw_page_text_is_kept_and_typed();
void verify_an_oversized_page_fails_alone_and_typed();
void verify_an_answer_for_no_sent_page_is_refused();
void verify_a_repetition_stop_merges_typed_and_reported();
void verify_a_page_with_an_invalid_table_cell_fails_that_page();

// limit_cases.cpp
void verify_abort_cancels_the_stream();
void verify_cancel_and_deadline_stop_before_rendering();
void verify_cancel_after_upload_ends_the_read();
void verify_cancel_reaches_a_stalled_render();
void verify_cancel_reaches_a_hung_open();
void verify_leg_budget_scales_with_the_page_span();
void verify_a_slow_serial_peer_fits_its_page_budget();
void verify_a_timed_out_leg_names_the_limit_that_ended_it();

}  // namespace vlm_convert_test
