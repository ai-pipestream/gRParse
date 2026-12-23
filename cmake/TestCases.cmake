# The tests that are more than a file. Each <name>_test.cpp holds main() and
# runs the cases of the files listed here; registering the test stays with the
# rest of its kind, and one executable is still one test.
if(NOT BUILD_TESTING)
  return()
endif()

target_sources(streaming-service-test PRIVATE
  tests/streaming_service/chunk_cases.cpp
  tests/streaming_service/collector_leg_cases.cpp
  tests/streaming_service/common.cpp
  tests/streaming_service/enrichment_cases.cpp
  tests/streaming_service/large_document_cases.cpp
  tests/streaming_service/model_pass_cases.cpp
  tests/streaming_service/page_stream_cases.cpp
  tests/streaming_service/pdf_fast_path_cases.cpp
  tests/streaming_service/pdf_route_cases.cpp
  tests/streaming_service/remote_source_cases.cpp
  tests/streaming_service/storage_format_cases.cpp
  tests/streaming_service/stream_capacity_cases.cpp
  tests/streaming_service/stream_document_cases.cpp
  tests/streaming_service/stream_parity_cases.cpp
  tests/streaming_service/stream_repair_cases.cpp
  tests/streaming_service/target_cases.cpp
  tests/streaming_service/task_cases.cpp
  tests/streaming_service/unary_cases.cpp
  tests/streaming_service/upload_cases.cpp
  tests/streaming_service/vlm_pipeline_cases.cpp)
