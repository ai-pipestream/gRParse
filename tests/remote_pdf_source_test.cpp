// Exercises the backend-client PDF source against an in-process fake
// PdfBackendService, so the wire conversion (bottom-left points to
// top-left pixels, font table joins, subset stripping, the OCR-skip gate,
// raster format conversion, typed load failures) is covered without a
// real backend running. Most fakes are written against the unary calls and
// serve gRParse's ParseStream through UnaryParseStreamBackend; those of
// stream_cases.cpp serve it themselves.
//
// The cases are in tests/remote_pdf_source/; this file runs them, in this order.

#include "remote_pdf_source/cases.h"
#include "support/check.h"

using namespace remote_pdf_source_test;

int main() {
  return grparse_test::run_test_main("remote-pdf-source-test", "all checks passed", {
      verify_a_page_and_its_raster,
      verify_the_open_carries_the_bytes_and_their_hash,
      verify_a_hash_mismatch_is_an_error,
      verify_bytes_required_is_an_error,
      verify_malformed_rasters_are_refused,
      verify_deadline_and_cancel_end_a_call,
      verify_passwords_are_tried_in_order,
      verify_one_stream_carries_the_document,
      verify_a_backend_without_the_stream_is_refused,
      verify_render_warnings_stay_on_their_page,
      verify_target_configuration,
  });
}
