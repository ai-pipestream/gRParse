#pragma once

// Every case of remote-pdf-source-test, by the file that holds it.
// tests/remote_pdf_source_test.cpp runs them in one process, in its order.

namespace remote_pdf_source_test {

// page_cases.cpp
void verify_a_page_and_its_raster();
void verify_target_configuration();

// upload_cases.cpp
void verify_the_open_carries_the_bytes_and_their_hash();
void verify_a_hash_mismatch_is_an_error();
void verify_bytes_required_is_an_error();

// raster_cases.cpp
void verify_malformed_rasters_are_refused();
void verify_deadline_and_cancel_end_a_call();

// password_cases.cpp
void verify_passwords_are_tried_in_order();

// stream_cases.cpp
void verify_one_stream_carries_the_document();
void verify_a_backend_without_the_stream_is_refused();
void verify_render_warnings_stay_on_their_page();

}  // namespace remote_pdf_source_test
