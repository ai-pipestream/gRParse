# ---- turboembed backend: contract, embedding and chunk engines, and tests ---
# The turboembed analysis contract is vendored under collectors/ (six files,
# pinned in collectors/PINS.tsv) and compiled by its own protoc step. Its
# files import one another by bare file name and its package is
# turbo.result.v1, so they stage at the root of the staged tree and their
# stubs land at the root of the generated one. The stubs join grparse_proto,
# the engines join grparse_core, and the tests join the suite.
set(TURBOEMBED_PROTO_NAMES
  turbo_analysis
  turbo_analyze_query
  turbo_pii_policy
  turbo_rerank_highlight
  turbo_search_projection
  turbo_typed_annotations)
configure_file(collectors/turbo_analysis.proto
  "${STAGED_PROTO_DIR}/turbo_analysis.proto" COPYONLY)
configure_file(collectors/turbo_analyze_query.proto
  "${STAGED_PROTO_DIR}/turbo_analyze_query.proto" COPYONLY)
configure_file(collectors/turbo_pii_policy.proto
  "${STAGED_PROTO_DIR}/turbo_pii_policy.proto" COPYONLY)
configure_file(collectors/turbo_rerank_highlight.proto
  "${STAGED_PROTO_DIR}/turbo_rerank_highlight.proto" COPYONLY)
configure_file(collectors/turbo_search_projection.proto
  "${STAGED_PROTO_DIR}/turbo_search_projection.proto" COPYONLY)
configure_file(collectors/turbo_typed_annotations.proto
  "${STAGED_PROTO_DIR}/turbo_typed_annotations.proto" COPYONLY)
set(TURBOEMBED_PROTOS "")
set(TURBOEMBED_PROTO_SOURCES "")
set(TURBOEMBED_GENERATED "")
set(TURBOEMBED_GENERATED_SOURCES "")
foreach(name IN LISTS TURBOEMBED_PROTO_NAMES)
  list(APPEND TURBOEMBED_PROTOS "${STAGED_PROTO_DIR}/${name}.proto")
  list(APPEND TURBOEMBED_PROTO_SOURCES "collectors/${name}.proto")
  list(APPEND TURBOEMBED_GENERATED
    "${GENERATED_DIR}/${name}.pb.cc" "${GENERATED_DIR}/${name}.pb.h")
  list(APPEND TURBOEMBED_GENERATED_SOURCES "${GENERATED_DIR}/${name}.pb.cc")
endforeach()
# Only turbo_analysis.proto declares a service.
list(APPEND TURBOEMBED_GENERATED
  "${GENERATED_DIR}/turbo_analysis.grpc.pb.cc" "${GENERATED_DIR}/turbo_analysis.grpc.pb.h")
list(APPEND TURBOEMBED_GENERATED_SOURCES "${GENERATED_DIR}/turbo_analysis.grpc.pb.cc")
add_custom_command(
  OUTPUT ${TURBOEMBED_GENERATED}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       ${TURBOEMBED_PROTOS}
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${STAGED_PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       "${STAGED_PROTO_DIR}/turbo_analysis.proto"
  DEPENDS ${TURBOEMBED_PROTO_SOURCES} protoc grpc_cpp_plugin
  VERBATIM)
target_sources(grparse_proto PRIVATE ${TURBOEMBED_GENERATED_SOURCES})
target_sources(grparse_core PRIVATE
  src/embeddings/turboembed_backend.cpp
  src/embeddings/turboembed_chunker.cpp
  src/embeddings/turboembed_config.cpp)
if(BUILD_TESTING)
  # turbo-chunk-map-test is the mapping of src/chunking, which reads this
  # contract's typed answer.
  foreach(test_name IN ITEMS turboembed-embedding-test turboembed-config-test
      turboembed-chunker-test turbo-chunk-map-test)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
    set_tests_properties(${test_name} PROPERTIES
      TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
    add_dependencies(grparse-tests ${test_name})
  endforeach()
  # read_embedding_config lives in the server's own source, not the library.
  target_sources(turboembed-config-test PRIVATE src/server_config.cpp)
  target_include_directories(turboembed-config-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  # compose.stack.turboembed.yaml requires a named server and names no local
  # backend (scripts/test/stack-turboembed-test.sh).
  add_test(NAME stack-turboembed
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/test/stack-turboembed-test.sh)
  set_tests_properties(stack-turboembed PROPERTIES TIMEOUT 60 LABELS grparse)
endif()
