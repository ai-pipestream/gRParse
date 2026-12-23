// The repository target (src/targets/repository_target.h): a conversion
// saved through ai.protomolt.proto.repo.v2.DocumentService.  The repository
// here is an in-process stand-in built from the same vendored stubs, and it
// keeps the rules of the real one that a client can get wrong: a credential
// on every call, content only for the parts a save writes, no
// client-supplied storage reference or write stamp on a blob, a blob without
// bytes only when the expected revision holds it, the declared length and
// SHA-256 of the streamed bytes, a PUT that replaces the whole part, a
// parser result admitted only when its shape is a type the repository has a
// schema for, compare-and-swap on the expected revision, and replay by
// operation id.  What it stores is read back and compared byte for byte
// with the bundle, so a save that "succeeded" without the bytes arriving
// fails here.
//
// The cases are in tests/repository_target/; this file runs them, in this order.

#include "repository_target/cases.h"
#include "support/check.h"

using namespace repository_target_test;

int main() {
  return grparse_test::run_test_main("repository-target-test", "ok", {
      verify_a_server_with_no_repository_refuses_the_target_by_name,
      verify_a_listed_target_policy_must_name_the_repository,
      verify_an_incomplete_target_is_refused_field_by_field,
      verify_the_settings_are_read_strictly_and_never_print_the_credential,
      verify_a_create_stores_the_document_typed_and_the_response_in_one_accession,
      verify_a_clean_conversion_is_a_clean_parse_with_no_error_text,
      verify_the_same_conversion_saved_twice_replays_without_sending_bytes,
      verify_a_stale_expectation_is_a_typed_conflict_not_a_save,
      verify_an_update_replaces_its_own_content_and_keeps_everyone_elses,
      verify_parser_results_that_do_not_read_back_whole_stop_the_save,
      verify_an_oversized_response_takes_a_second_accession,
      verify_a_first_accession_with_no_blob_to_keep_empties_this_targets_stale_ones,
      verify_a_second_accession_that_fails_says_what_did_commit,
      verify_the_repositorys_refusals_arrive_typed,
      verify_an_answer_that_names_another_operation_is_not_believed,
      verify_an_unreachable_repository_fails_the_delivery_loudly,
  });
}
