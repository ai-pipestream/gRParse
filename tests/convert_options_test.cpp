//
// The cases are in tests/convert_options/; this file runs them, in this order.

#include "convert_options/cases.h"
#include "support/check.h"

using namespace convert_options_test;

int main() {
  return grparse_test::run_test_main("convert-options-test", "ok", {
      verify_unsupported_vlm_custom_fields,
      verify_unimplemented_nested_ocr_options,
      verify_formatting_fallback_mode_is_a_closed_set,
      verify_from_formats_may_name_calendar,
      verify_formatting_fallback_stays_field_76_beside_calendar,
      verify_replace_broken_and_rapidocr_orientation_options,
      verify_picture_description_custom_config_is_wired,
      verify_typed_rejections_and_heading_options,
      verify_vlm_response_formats_are_typed,
      verify_trust_remote_code_is_inline_only,
      verify_parity_1_37_options,
      verify_chart_and_caption_options,
      verify_hybrid_chunking_is_validated,
      verify_unread_options_are_rejected_unless_default,
      verify_accepted_and_ignored_options_are_noticed,
      verify_collector_rules_are_typed,
      verify_retired_bags_stay_reserved,
      verify_is_pdf_prefers_the_signature,
      verify_status_from_exception_covers_every_throw,
      verify_outcome_from_exception_is_a_failure,
      verify_chart_policy_resolution,
      verify_unspecified_chart_engine_is_refused_by_field,
      verify_doclang_export_options,
      verify_picture_description_api_call_is_typed,
      verify_picture_description_headers_stay_on_their_endpoint,
      verify_options_digest_hashes_only_decisive_options,
      verify_settings_digest_follows_settings_and_models,
      verify_unary_and_stream_tuning_match,
  });
}
