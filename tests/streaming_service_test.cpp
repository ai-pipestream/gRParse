// Runs every case of tests/streaming_service/ in one process, in this order.

#include "streaming_service/cases.h"
#include "streaming_service/common.h"
#include "streaming_service/pdf.h"
#include "support/check.h"

using namespace streaming_service_test;

int main() {
  return grparse_test::run_test_main("streaming-service-test", {
      [] {
        // Remote services on: the parity checks send Docling's
        // picture_description_api; the default-off gate has its own server.
        TestServer server(0ms, false, {}, /*remote_services=*/true);
        verify_ordered_page_stream(&server);
        verify_data_after_complete_is_rejected(&server);
        verify_unary_uses_scheduler_and_shared_assembly(&server);
        verify_stream_document_inline_sources(&server);
        verify_stream_document_types_a_partial_conversion(&server);
        verify_stream_document_refuses_requests(&server);
        verify_stream_document_cancels_with_the_client();
        verify_unsupported_options_are_rejected(&server);
        verify_a_calendar_input_is_not_implemented(&server);
        verify_parity_options_and_confidence(&server);
        verify_remote_services_are_opt_in();
        verify_recognition_options_steer_the_cv_leg(&server);
        verify_unary_multi_format_exports(&server);
        verify_unary_zip_target_delivers_an_archive(&server);
        verify_unary_repository_target_is_refused_or_reported(&server);
        verify_unary_unimplemented_targets_are_refused(&server);
        verify_stream_resolves_recognition_options();
        verify_stream_carries_source_warnings_typed();
        verify_a_cut_off_table_structure_decode_reaches_the_caller_typed();
        verify_unary_digital_path_bypasses_ocr();
        verify_a_failed_sharper_picture_render_reaches_the_caller_typed();
        verify_wide_page_window_streams_completely();
        verify_deadline_cancels_scheduler_work();
        verify_unary_storage_suffix_routes_in_process(&server);
        verify_render_omissions_reach_the_caller(&server);
        verify_stream_document_reports_render_omissions(&server);
        verify_stream_storage_content_type_routes_in_process(&server);
        verify_unnamed_ebml_uploads_route_to_asr(&server);
        verify_structure_validation_on_the_wire(&server);
        verify_table_cell_limits_on_the_wire(&server);
        verify_stream_document_sends_the_whole_conversion(&server);
        verify_ignored_options_are_noticed_on_every_surface(&server);
        verify_get_service_info(&server);
        verify_unary_callback_path_admits_concurrent_conversions();
        verify_unary_cancellation_finishes_without_wedging();
        verify_pdf_fast_path_skips_the_cv_pipeline();
        verify_unary_parse_says_when_enrichment_crops_are_missing();
        verify_enrichment_without_a_service_is_partial();
        verify_pdf_formula_enrichment_leaves_a_fold_without_formulas();
        verify_stream_holds_a_collectors_data_uri_image_as_bytes();
        verify_pdf_searchable_scan_takes_the_cv_path();
        verify_pdf_classification_restricts_recognition();
        verify_pdf_ocr_recommendation_takes_the_cv_path();
        verify_streaming_pdf_ocr_recommendation_takes_the_cv_path();
        verify_streaming_forced_ocr_starts_before_the_inspector_trailer();
        verify_pdf_mixed_recommendation_stays_on_named_pages();
        verify_pdf_template_form_recommendation_forces_every_page();
        verify_pdf_mixed_recommendation_without_reasons_forces_every_page();
        verify_streaming_pdf_mixed_recommendation_stays_on_named_pages();
        verify_streamed_cv_route_carries_what_the_unary_route_does();
        verify_unary_inspector_catalog_skips_the_backend();
        verify_unary_backend_catalog_fills_when_no_inspector_ran();
        verify_streamed_backend_catalog_lands_on_pages();
        verify_stream_without_repair_keeps_catalog_warnings();
        verify_submitted_early_still_carries_inspector_page_labels();
        verify_streamed_inspector_page_labels_land_on_page_events();
        verify_links_of_the_file_are_on_the_words_read();
        verify_pages_ahead_of_the_inspector_have_what_the_file_says();
        verify_an_inspector_without_metadata_holds_no_page();
        verify_streamed_pdf_fallback_is_a_typed_warning();
        verify_inspector_failure_after_an_early_cv_start_is_a_typed_warning();
        verify_stream_carries_what_the_unary_claims_hold();
        verify_streamed_fast_path_carries_the_form_fields();
        verify_streamed_fast_path_runs_the_enrichment_leg();
        verify_enrichment_timeout_fails_request_and_stream();
        verify_streamed_cv_route_runs_the_enrichment_leg();
        verify_streamed_enrichment_failure_is_stated();
        verify_stream_names_the_unary_steps_it_does_not_run();
        verify_pdf_collector_failure_degrades_to_the_cv_path();
        verify_queued_then_cancelled_call_never_dials_a_collector();
        verify_remote_legs_get_a_per_call_document_id();
        {
          FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
          PdfInspectorServer inspector_server(&inspector);
          verify_collector_pages_return_no_scheduler_credit(inspector_server.target());
        }
        verify_stream_rejects_invalid_collectors(&server);
        verify_document_timeout_bounds_the_cv_leg();
        verify_stream_document_timeout_bounds_the_cv_leg();
        verify_stream_page_range_emits_original_numbers();
        verify_stream_ebcdic_layout_and_lol_html_options();
        verify_stream_options_render_scale_reaches_unlimited_ocr();
        verify_stream_rejects_scalar_and_options_conflicts(&server);
        verify_inflight_byte_budget();
        verify_incremental_digests_match_the_whole_upload();
        verify_stream_hands_the_chunk_digest_to_the_source();
        verify_stream_total_bytes_hint();
        verify_remote_source_is_charged_after_the_fetch();
        verify_remote_fetches_wait_for_a_slot();
        verify_stream_document_fetches_remote_sources();
        verify_convert_task_matches_the_unary_conversion(&server);
        verify_watch_streams_the_task_to_its_end(&server);
        verify_task_registry_bounds();
        verify_finished_watch_frees_its_place_before_its_status_is_sent();
        verify_stream_chunks_holds_the_fetched_charge_until_written();
        verify_streaming_pdf_fast_path_emits_the_collector_document();
        verify_streaming_pdf_fast_path_projects_pages();
        verify_collector_document_moves_into_its_event();
        verify_streaming_pdf_fast_path_streams_page_by_page();
        verify_streaming_pdf_hands_the_rest_to_the_cv_path();
        verify_streaming_pdf_leaves_the_links_of_the_inspector_s_pages_alone();
        verify_streaming_pdf_page_by_page_names_the_page_without_a_preview();
        verify_streaming_pdf_handed_to_the_cv_path_keeps_the_preview_warning();
        verify_streamed_pages_plus_repair_rebuild_the_document();
        verify_collector_delta_does_not_block_write_done();
        verify_cancel_during_fold_delta_skips_repair();
        verify_stream_is_invariant_under_worker_counts();
        verify_repair_delta_opt_out_keeps_no_fold();
        verify_structure_validation_reaches_cv_pages();
        verify_streaming_pdf_fast_path_renders_previews();
        verify_streaming_pdf_fast_path_skips_previews_when_off();
        verify_unary_pdf_fast_path_names_the_page_without_a_preview();
        verify_unary_pdf_fast_path_says_when_no_preview_could_be_rendered();
        verify_unary_pdf_fast_path_renders_previews_of_an_encrypted_pdf();
        verify_streaming_pdf_fast_path_renders_previews_of_an_encrypted_pdf();
        verify_streaming_pdf_fast_path_names_the_page_without_a_preview();
        verify_pdf_without_backend_fails_precondition();
        verify_streaming_pdf_classification_restricts_recognition();
        verify_pages_stream_before_the_document_finishes();
        verify_routed_scan_pages_stream_before_the_document_finishes();
        verify_stream_charge_follows_the_bytes();
        verify_stream_chunks_returns_its_charge_when_the_reader_cancels();
        verify_streaming_pdf_router_cancels_with_the_client();
        verify_stream_admission_cap();
        verify_finished_stream_frees_its_slot_before_its_status_is_sent();
        verify_refused_leg_is_a_capacity_failure();
        verify_stream_threads_stay_bounded_under_load();
        verify_hierarchical_chunk_rpc_carries_digest_and_offsets(&server);
        verify_hybrid_chunk_rpc_merges_and_validates(&server);
        verify_hybrid_chunk_rpc_states_the_budget_of_a_model(&server);
        verify_a_refusal_after_the_parse_names_the_call(&server);
        verify_stream_chunks_matches_the_unary_chunkers(&server);
        verify_the_retired_chunk_maps_are_off_the_wire();
        verify_vlm_pipeline_document_carries_the_parse_identity();
        verify_vlm_pipeline_losses_reach_the_caller_typed();
        verify_vlm_pipeline_oversized_page_fails_alone_typed();
        verify_vlm_pipeline_response_carries_text_offsets();
        verify_chunk_rpcs_refuse_targets_and_surface_failures(&server);
        verify_chunk_embeddings_rpc();
        verify_disabled_embeddings_on_every_chunk_rpc(&server);
        verify_a_disabled_model_pass_is_warned_once_per_document();
        verify_an_explicit_request_for_a_disabled_pass_is_rejected();
      },
  });
}
