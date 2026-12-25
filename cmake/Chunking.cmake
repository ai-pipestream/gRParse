# The chunkers (src/chunking): their sources, which are part of grparse_core,
# and the test of the hybrid chunker's packing. Their other tests are in
# CMakeLists.txt.
target_sources(grparse_core PRIVATE
  src/chunking/chunk_options.cpp
  src/chunking/chunk_proto.cpp
  src/chunking/chunker.cpp
  src/chunking/document_walk.cpp
  src/chunking/heading_content.cpp
  src/chunking/hybrid_options.cpp
  src/chunking/hybrid_passes.cpp
  src/chunking/pack_spans.cpp
  src/chunking/sentence_rules.cpp
  src/chunking/table_text.cpp
  src/chunking/text_offsets.cpp
  src/chunking/token_counter.cpp)

if(BUILD_TESTING)
  add_executable(chunk-pack-test tests/chunk_pack_test.cpp)
  target_include_directories(chunk-pack-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_link_libraries(chunk-pack-test PRIVATE grparse_core grparse_flags)
  add_test(NAME chunk-pack-test COMMAND chunk-pack-test)
  add_dependencies(grparse-tests chunk-pack-test)
  set_tests_properties(chunk-pack-test PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse
    ENVIRONMENT "GRPARSE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
endif()
