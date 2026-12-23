//
// The cases are in tests/targets/; this file runs them, in this order.

#include <cstdlib>

#include "targets/cases.h"
#include "support/check.h"

using namespace targets_test;

int main() {
  ::setenv("GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS", "1", 1);
  return grparse_test::run_test_main("targets-test", {
      verify_sha256_matches_the_published_vectors,
      verify_sha256_takes_pieces_including_empty_ones,
      verify_bundles_are_reproducible,
      verify_bundle_carries_the_canonical_file_set,
      verify_document_json_is_written_only_on_request,
      verify_manifest_describes_every_member,
      verify_the_manifest_is_a_typed_message,
      verify_the_json_manifest_says_what_the_typed_manifest_says,
      verify_the_bundle_carries_the_conversions_status_and_outputs,
      verify_an_image_the_bundle_cannot_write_is_reported,
      verify_an_image_member_is_never_named_for_a_type_it_is_not,
      verify_an_image_in_the_data_field_is_a_member,
      verify_sigv4_matches_the_published_vector,
      verify_sigv4_signs_the_session_token,
      verify_region_comes_from_the_endpoint,
      verify_explicit_region_overrides_endpoint,
      verify_uploads_land_as_objects,
      verify_session_token_is_refused_over_http,
      verify_session_token_is_refused_without_verification,
      verify_ambient_credentials_need_verification,
      verify_endpoint_hygiene,
      verify_a_partial_failure_reports_the_written_objects,
      verify_a_refused_upload_fails_without_leaking,
      verify_incomplete_targets_are_rejected,
      verify_a_loopback_store_is_refused_by_default,
  });
}
