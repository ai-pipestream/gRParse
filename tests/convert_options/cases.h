#pragma once

// Every case of convert-options-test, by the file that holds it.
// tests/convert_options_test.cpp runs them in one process, in its order.

namespace convert_options_test {

// option_check_cases.cpp
void verify_chart_and_caption_options();
void verify_hybrid_chunking_is_validated();
void verify_unread_options_are_rejected_unless_default();
void verify_collector_rules_are_typed();
void verify_retired_bags_stay_reserved();
void verify_parity_1_37_options();
void verify_typed_rejections_and_heading_options();
void verify_unspecified_chart_engine_is_refused_by_field();
void verify_unimplemented_nested_ocr_options();
void verify_formatting_fallback_mode_is_a_closed_set();
void verify_from_formats_may_name_calendar();
void verify_formatting_fallback_stays_field_76_beside_calendar();
void verify_replace_broken_and_rapidocr_orientation_options();
void verify_unary_and_stream_tuning_match();

// model_option_cases.cpp
void verify_chart_policy_resolution();
void verify_picture_description_api_call_is_typed();
void verify_picture_description_headers_stay_on_their_endpoint();
void verify_vlm_response_formats_are_typed();
void verify_trust_remote_code_is_inline_only();
void verify_picture_description_custom_config_is_wired();
void verify_unsupported_vlm_custom_fields();

// option_result_cases.cpp
void verify_accepted_and_ignored_options_are_noticed();
void verify_is_pdf_prefers_the_signature();
void verify_status_from_exception_covers_every_throw();
void verify_outcome_from_exception_is_a_failure();
void verify_doclang_export_options();
void verify_options_digest_hashes_only_decisive_options();
void verify_settings_digest_follows_settings_and_models();

}  // namespace convert_options_test
