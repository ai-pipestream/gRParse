#pragma once

// Every case of streaming-service-test, by the file that holds it.
// tests/streaming_service_test.cpp runs them in one process, in its order.

#include <string>

namespace streaming_service_test {

class TestServer;

// page_stream_cases.cpp
void verify_wide_page_window_streams_completely();
void verify_ordered_page_stream(TestServer* server);
void verify_data_after_complete_is_rejected(TestServer* server);
void verify_deadline_cancels_scheduler_work();
void verify_stream_carries_source_warnings_typed();
void verify_a_cut_off_table_structure_decode_reaches_the_caller_typed();
void verify_stream_resolves_recognition_options();
void verify_a_failed_sharper_picture_render_reaches_the_caller_typed();
void verify_stream_rejects_invalid_collectors(TestServer* server);
void verify_stream_document_timeout_bounds_the_cv_leg();
void verify_stream_page_range_emits_original_numbers();
void verify_stream_rejects_scalar_and_options_conflicts(TestServer* server);

// stream_document_cases.cpp
void verify_stream_document_inline_sources(TestServer* server);
void verify_stream_document_types_a_partial_conversion(TestServer* server);
void verify_stream_document_refuses_requests(TestServer* server);
void verify_stream_document_cancels_with_the_client();
void verify_stream_document_sends_the_whole_conversion(TestServer* server);
void verify_ignored_options_are_noticed_on_every_surface(TestServer* server);

// unary_cases.cpp
void verify_unary_uses_scheduler_and_shared_assembly(TestServer* server);
void verify_unsupported_options_are_rejected(TestServer* server);
void verify_a_calendar_input_is_not_implemented(TestServer* server);
void verify_remote_services_are_opt_in();
void verify_parity_options_and_confidence(TestServer* server);
void verify_recognition_options_steer_the_cv_leg(TestServer* server);
void verify_unary_digital_path_bypasses_ocr();
void verify_get_service_info(TestServer* server);
void verify_unary_callback_path_admits_concurrent_conversions();
void verify_unary_cancellation_finishes_without_wedging();
void verify_document_timeout_bounds_the_cv_leg();

// target_cases.cpp
void verify_unary_multi_format_exports(TestServer* server);
void verify_unary_zip_target_delivers_an_archive(TestServer* server);
void verify_unary_repository_target_is_refused_or_reported(TestServer* server);
void verify_unary_unimplemented_targets_are_refused(TestServer* server);

// storage_format_cases.cpp
void verify_unary_storage_suffix_routes_in_process(TestServer* server);
void verify_render_omissions_reach_the_caller(TestServer* server);
void verify_stream_document_reports_render_omissions(TestServer* server);
void verify_stream_storage_content_type_routes_in_process(TestServer* server);
void verify_structure_validation_on_the_wire(TestServer* server);
void verify_table_cell_limits_on_the_wire(TestServer* server);

// media_route_cases.cpp
void verify_unnamed_ebml_uploads_route_to_asr(TestServer* server);

// collector_leg_cases.cpp
void verify_remote_legs_get_a_per_call_document_id();
void verify_collector_pages_return_no_scheduler_credit(const std::string& pdf_target);
void verify_stream_ebcdic_layout_and_lol_html_options();
void verify_stream_options_render_scale_reaches_unlimited_ocr();
void verify_queued_then_cancelled_call_never_dials_a_collector();

// remote_source_cases.cpp
void verify_inflight_byte_budget();
void verify_remote_source_is_charged_after_the_fetch();
void verify_stream_chunks_holds_the_fetched_charge_until_written();
void verify_remote_fetches_wait_for_a_slot();
void verify_stream_document_fetches_remote_sources();

// task_cases.cpp
void verify_convert_task_matches_the_unary_conversion(TestServer* server);
void verify_watch_streams_the_task_to_its_end(TestServer* server);
void verify_task_registry_bounds();
void verify_finished_watch_frees_its_place_before_its_status_is_sent();

// stream_capacity_cases.cpp
void verify_stream_charge_follows_the_bytes();
void verify_streaming_pdf_router_cancels_with_the_client();
void verify_stream_admission_cap();
void verify_finished_stream_frees_its_slot_before_its_status_is_sent();
void verify_refused_leg_is_a_capacity_failure();
void verify_stream_threads_stay_bounded_under_load();

// pdf_route_cases.cpp
void verify_pdf_fast_path_skips_the_cv_pipeline();
void verify_pdf_searchable_scan_takes_the_cv_path();
void verify_pdf_ocr_recommendation_takes_the_cv_path();
void verify_streaming_pdf_ocr_recommendation_takes_the_cv_path();
void verify_streaming_forced_ocr_starts_before_the_inspector_trailer();
void verify_pdf_classification_restricts_recognition();
void verify_pdf_mixed_recommendation_stays_on_named_pages();
void verify_pdf_template_form_recommendation_forces_every_page();
void verify_pdf_mixed_recommendation_without_reasons_forces_every_page();
void verify_pdf_collector_failure_degrades_to_the_cv_path();
void verify_pages_stream_before_the_document_finishes();
void verify_routed_scan_pages_stream_before_the_document_finishes();
void verify_pdf_without_backend_fails_precondition();
void verify_streaming_pdf_classification_restricts_recognition();
void verify_streaming_pdf_mixed_recommendation_stays_on_named_pages();

// pdf_fast_path_cases.cpp
void verify_streaming_pdf_fast_path_emits_the_collector_document();
void verify_streaming_pdf_fast_path_projects_pages();
void verify_streaming_pdf_fast_path_renders_previews();
void verify_streaming_pdf_fast_path_skips_previews_when_off();
void verify_unary_pdf_fast_path_names_the_page_without_a_preview();
void verify_unary_pdf_fast_path_says_when_no_preview_could_be_rendered();
void verify_unary_pdf_fast_path_renders_previews_of_an_encrypted_pdf();
void verify_streaming_pdf_fast_path_renders_previews_of_an_encrypted_pdf();
void verify_streaming_pdf_fast_path_names_the_page_without_a_preview();
void verify_streaming_pdf_fast_path_streams_page_by_page();
void verify_streaming_pdf_hands_the_rest_to_the_cv_path();
void verify_streaming_pdf_leaves_the_links_of_the_inspector_s_pages_alone();
void verify_streaming_pdf_page_by_page_names_the_page_without_a_preview();
void verify_streaming_pdf_handed_to_the_cv_path_keeps_the_preview_warning();

// large_document_cases.cpp
void verify_stream_holds_a_collectors_data_uri_image_as_bytes();
void verify_collector_document_moves_into_its_event();
void verify_collector_delta_does_not_block_write_done();
void verify_cancel_during_fold_delta_skips_repair();

// stream_repair_cases.cpp
void verify_streamed_pages_plus_repair_rebuild_the_document();
void verify_stream_is_invariant_under_worker_counts();
void verify_repair_delta_opt_out_keeps_no_fold();
void verify_structure_validation_reaches_cv_pages();

// stream_parity_cases.cpp
void verify_streamed_cv_route_carries_what_the_unary_route_does();
void verify_unary_inspector_catalog_skips_the_backend();
void verify_unary_backend_catalog_fills_when_no_inspector_ran();
void verify_streamed_backend_catalog_lands_on_pages();
void verify_stream_without_repair_keeps_catalog_warnings();
void verify_submitted_early_still_carries_inspector_page_labels();
void verify_streamed_inspector_page_labels_land_on_page_events();
void verify_links_of_the_file_are_on_the_words_read();
void verify_pages_ahead_of_the_inspector_have_what_the_file_says();
void verify_an_inspector_without_metadata_holds_no_page();
void verify_streamed_pdf_fallback_is_a_typed_warning();
void verify_inspector_failure_after_an_early_cv_start_is_a_typed_warning();
void verify_stream_carries_what_the_unary_claims_hold();
void verify_streamed_fast_path_carries_the_form_fields();
void verify_stream_names_the_unary_steps_it_does_not_run();

// enrichment_cases.cpp
void verify_pdf_formula_enrichment_leaves_a_fold_without_formulas();
void verify_enrichment_without_a_service_is_partial();
void verify_unary_parse_says_when_enrichment_crops_are_missing();
void verify_streamed_fast_path_runs_the_enrichment_leg();
void verify_streamed_cv_route_runs_the_enrichment_leg();
void verify_streamed_enrichment_failure_is_stated();
void verify_enrichment_timeout_fails_request_and_stream();

// chunk_cases.cpp
void verify_chunk_rpcs_refuse_targets_and_surface_failures(TestServer* server);
void verify_hierarchical_chunk_rpc_carries_digest_and_offsets(TestServer* server);
void verify_hybrid_chunk_rpc_merges_and_validates(TestServer* server);
void verify_hybrid_chunk_rpc_states_the_budget_of_a_model(TestServer* server);
void verify_a_refusal_after_the_parse_names_the_call(TestServer* server);
void verify_the_retired_chunk_maps_are_off_the_wire();
void verify_stream_chunks_matches_the_unary_chunkers(TestServer* server);
void verify_stream_chunks_returns_its_charge_when_the_reader_cancels();
void verify_chunk_embeddings_rpc();
void verify_disabled_embeddings_on_every_chunk_rpc(TestServer* server);

// vlm_pipeline_cases.cpp
void verify_vlm_pipeline_document_carries_the_parse_identity();
void verify_vlm_pipeline_losses_reach_the_caller_typed();
void verify_vlm_pipeline_oversized_page_fails_alone_typed();
void verify_vlm_pipeline_response_carries_text_offsets();

// model_pass_cases.cpp
void verify_a_disabled_model_pass_is_warned_once_per_document();
void verify_an_explicit_request_for_a_disabled_pass_is_rejected();

// upload_cases.cpp
void verify_incremental_digests_match_the_whole_upload();
void verify_stream_hands_the_chunk_digest_to_the_source();
void verify_stream_total_bytes_hint();

}  // namespace streaming_service_test
