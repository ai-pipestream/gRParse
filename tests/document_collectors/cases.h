#pragma once

// Every case of document-collectors-test, by the file that holds it.
// tests/document_collectors_test.cpp runs them in one process, in its order.

namespace document_collectors_test {

// asr_cases.cpp
void verify_asr_forwarded_enum_numbers_match_contract();
void verify_asr_collects_document();
void verify_asr_surfaces_decode_warnings();
void verify_asr_forwards_pipeline_options();
void verify_asr_request_model_needs_no_deployment_model();
void verify_transport_class_collapses_to_unavailable();
void verify_asr_option_failure_status_survives();

// email_cases.cpp
void verify_email_collects_document_and_warnings();
void verify_missing_trailer_fails();
void verify_email_html_body_folds_through_markup();
void verify_email_plain_body_skips_markup();
void verify_email_html_body_without_markup_warns();

// xml_cases.cpp
void verify_xml_collects_document_and_formats_warnings();
void verify_caller_status_classes_survive();
void verify_inbound_deadline_bounds_a_hanging_collector();
void verify_cancellation_ends_a_hanging_collector();
void verify_silent_collector_fails_on_keepalive();

// ebcdic_cases.cpp
void verify_ebcdic_forwards_layout_and_collects();
void verify_ebcdic_without_layout_never_dials();

// epub_cases.cpp
void verify_epub_collects_document();
void verify_missing_document_event_fails();
void verify_epub_book_folds_chapters_and_images();
void verify_epub_book_stream_has_a_byte_cap();
void verify_epub_book_dials_chapters_while_the_stream_is_in_flight();
void verify_epub_book_folds_chapters_in_spine_order();
void verify_epub_book_without_markup_keeps_the_skeleton();
void verify_markup_forwards_hint_and_collects();
void verify_epub_book_survives_a_failing_chapter();
void verify_epub_book_leaves_out_images_too_large_to_inline();
void verify_epub_book_says_when_the_warning_list_was_full();

// lol_html_cases.cpp
void verify_lol_html_forwards_rules_and_folds();
void verify_lol_html_captures_page_identity();
void verify_lol_html_decodes_json_ld();
void verify_lol_html_without_rules_never_dials();
void verify_lol_html_in_band_error_is_terminal();

// lol_html_fold_cases.cpp
void verify_lol_html_folds_full_api_surface();
void verify_lol_html_reassembles_raw_text_chunks();
void verify_lol_html_instance_identity_and_raw_nodes();

// fastwarc_cases.cpp
void verify_fastwarc_streams_both_ways_without_deadlock();
void verify_fastwarc_deadline_is_a_failure();
void verify_fastwarc_folds_records_and_warnings();
void verify_fastwarc_captures_web_provenance();
void verify_fastwarc_response_supersedes_the_request_record();
void verify_fastwarc_framing_error_keeps_records();
void verify_fastwarc_framing_error_without_a_position_states_no_offset();
void verify_fastwarc_lost_framing_without_records_is_a_failure();
void verify_fastwarc_payload_read_failure_keeps_the_open_record();
void verify_fastwarc_transport_failure_without_records();
void verify_fastwarc_transport_failure_after_records_is_typed();
void verify_fastwarc_truncates_payload_text();
void verify_fastwarc_payload_text_is_utf8();
void verify_fastwarc_leaves_an_encoded_payload_out();

// calamine_cases.cpp
void verify_calamine_folds_sheets();
void verify_calamine_falls_back_to_handles_on_unimplemented();
void verify_calamine_stream_failures();
void verify_calamine_terminal_error_does_not_wait_out_the_deadline();
void verify_calamine_sheet_failure_still_closes();
void verify_calamine_cuts_a_sheet_table_to_its_used_range();
void verify_calamine_unreachable_endpoint_degrades();

// calamine_fanout_cases.cpp
void verify_calamine_fanout_merges_without_a_second_body();
void verify_calamine_fanout_keeps_its_body_when_the_primary_failed();
void verify_calamine_partial_read_keeps_libreoffice_cells();
void verify_calamine_handle_partial_read_keeps_libreoffice_cells();

// pdf_cases.cpp
void verify_pdf_collects_document_classification_and_warnings();
void verify_pdf_collector_failure_is_an_outcome();
void verify_pdf_endpoint_configuration();
void verify_pdf_plain_leg_returns_the_document();
void verify_pdf_lists_the_links_of_the_file();
void verify_pdf_says_what_the_file_has_ahead_of_the_pages();
void verify_pdf_says_what_it_knows_when_the_inspector_ends_early();
void verify_pdf_page_range_forwards_as_a_span();
void verify_pdf_out_of_range_warning_prints_by_name();

// pdf_routing_cases.cpp
void verify_pdf_scanned_reports_the_ocr_page_set();
void verify_pdf_routing_decision_logic();
void verify_pdf_ocr_recommendation_routing();
void verify_pdf_encoding_issues_defeat_the_fast_path();
void verify_encoding_issues_on_named_pages_distrust_only_those();
void verify_pdf_searchable_scan_refuses_the_fast_path();
void verify_pdf_extraction_verdicts_name_ocr_pages();
void verify_pdf_encoding_verdicts_are_kept_by_page();
void verify_pdf_empty_fold_refuses_the_fast_path();

}  // namespace document_collectors_test
