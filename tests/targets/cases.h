#pragma once

// Every case of targets-test, by the file that holds it.
// tests/targets_test.cpp runs them in one process, in its order.

namespace targets_test {

// bundle_cases.cpp
void verify_bundles_are_reproducible();
void verify_bundle_carries_the_canonical_file_set();
void verify_the_manifest_is_a_typed_message();
void verify_the_json_manifest_says_what_the_typed_manifest_says();
void verify_manifest_describes_every_member();
void verify_document_json_is_written_only_on_request();
void verify_the_bundle_carries_the_conversions_status_and_outputs();
void verify_an_image_the_bundle_cannot_write_is_reported();
void verify_an_image_in_the_data_field_is_a_member();
void verify_an_image_member_is_never_named_for_a_type_it_is_not();

// object_store_cases.cpp
void verify_sha256_matches_the_published_vectors();
void verify_sha256_takes_pieces_including_empty_ones();
void verify_sigv4_matches_the_published_vector();
void verify_sigv4_signs_the_session_token();
void verify_region_comes_from_the_endpoint();
void verify_explicit_region_overrides_endpoint();
void verify_uploads_land_as_objects();
void verify_a_refused_upload_fails_without_leaking();
void verify_a_partial_failure_reports_the_written_objects();
void verify_session_token_is_refused_over_http();
void verify_session_token_is_refused_without_verification();
void verify_ambient_credentials_need_verification();
void verify_endpoint_hygiene();
void verify_incomplete_targets_are_rejected();
void verify_a_loopback_store_is_refused_by_default();

}  // namespace targets_test
