#pragma once

// Every case of repository-target-test, by the file that holds it.
// tests/repository_target_test.cpp runs them in one process, in its order.

namespace repository_target_test {

// refusal_cases.cpp
void verify_a_server_with_no_repository_refuses_the_target_by_name();
void verify_a_listed_target_policy_must_name_the_repository();
void verify_an_incomplete_target_is_refused_field_by_field();
void verify_the_settings_are_read_strictly_and_never_print_the_credential();

// save_cases.cpp
void verify_a_create_stores_the_document_typed_and_the_response_in_one_accession();
void verify_a_clean_conversion_is_a_clean_parse_with_no_error_text();
void verify_the_same_conversion_saved_twice_replays_without_sending_bytes();
void verify_a_stale_expectation_is_a_typed_conflict_not_a_save();
void verify_an_update_replaces_its_own_content_and_keeps_everyone_elses();
void verify_parser_results_that_do_not_read_back_whole_stop_the_save();
void verify_an_oversized_response_takes_a_second_accession();
void verify_a_first_accession_with_no_blob_to_keep_empties_this_targets_stale_ones();
void verify_a_second_accession_that_fails_says_what_did_commit();
void verify_the_repositorys_refusals_arrive_typed();
void verify_an_answer_that_names_another_operation_is_not_believed();
void verify_an_unreachable_repository_fails_the_delivery_loudly();

}  // namespace repository_target_test
