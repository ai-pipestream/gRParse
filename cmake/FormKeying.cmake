# Geometric form field keying (#561): src/form_keying picks the printed text
# that names each PDF form widget by solving a small integer program per page.
#
# The reference implementation it is held to (tests/form_keying/reference)
# solves that program with HiGHS 1.12.0. The same solver at the same version,
# fed the same rows and columns in the same order, picks the same optimum
# among ties, so the pin moves only together with the reference fixtures
# under tests/form_keying.
#
# HiGHS is added EXCLUDE_FROM_ALL so only the library builds: not its command
# line tool, examples or install rules. Its own tests are switched off around
# the call because it reads BUILD_TESTING, which is gRParse's switch here.
FetchContent_Declare(highs SOURCE_SUBDIR disabled
  GIT_REPOSITORY https://github.com/ERGO-Code/HiGHS.git
  GIT_TAG v1.12.0
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(highs)
set(GRPARSE_SAVED_BUILD_TESTING "${BUILD_TESTING}")
set(BUILD_TESTING OFF)
set(FAST_BUILD ON CACHE BOOL "" FORCE)
set(BUILD_CXX_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
# The solver reads no model files here, so it needs no zlib.
set(ZLIB OFF CACHE BOOL "" FORCE)
add_subdirectory("${highs_SOURCE_DIR}" "${highs_BINARY_DIR}" EXCLUDE_FROM_ALL)
set(BUILD_TESTING "${GRPARSE_SAVED_BUILD_TESTING}")
# Its headers warn under gRParse's flags, so they are system headers here.
set_target_properties(highs PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
  "$<TARGET_PROPERTY:highs,INTERFACE_INCLUDE_DIRECTORIES>")

# A library of its own: it knows boxes and text, not protobuf or gRPC, and
# every number in it has to come out as the reference computes it. GCC contracts
# a*b+c into one fused instruction where the target has one (aarch64 always),
# which rounds once where the reference rounds twice, so contraction is off.
add_library(grparse_form_keying STATIC
  src/form_keying/assign.cpp
  src/form_keying/atom_set.cpp
  src/form_keying/candidate_groups.cpp
  src/form_keying/candidates.cpp
  src/form_keying/column_heads.cpp
  src/form_keying/geometry.cpp
  src/form_keying/inputs.cpp
  src/form_keying/leaders.cpp
  src/form_keying/milp.cpp
  src/form_keying/entry_lines.cpp
  src/form_keying/first_lines.cpp
  src/form_keying/grid_lines.cpp
  src/form_keying/hint_heads.cpp
  src/form_keying/line_end_boxes.cpp
  src/form_keying/numbered_boxes.cpp
  src/form_keying/numbered_lines.cpp
  src/form_keying/printed_cells.cpp
  src/form_keying/penalties.cpp
  src/form_keying/plan.cpp
  src/form_keying/program.cpp
  src/form_keying/reading_slots.cpp
  src/form_keying/rules.cpp
  src/form_keying/symmetry.cpp
  src/form_keying/tables.cpp
  src/form_keying/text.cpp
  src/form_keying/types.cpp)
target_include_directories(grparse_form_keying PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(grparse_form_keying PRIVATE -ffp-contract=off)
target_link_libraries(grparse_form_keying PRIVATE highs::highs grparse_flags)
target_link_libraries(grparse_core PUBLIC grparse_form_keying)

if(BUILD_TESTING)
  # The units test pins the pieces that stand in for the reference's
  # runtime (set order, sum, str predicates, solver messages). The parity test replays every page under
  # tests/form_keying/fixtures, each recorded from the reference implementation by
  # tests/form_keying/reference, and compares the whole answer. The column
  # heads test, the printed sides test, the printed across test, the own
  # cell test, the parts test, the option entry test, the numbered lines
  # test, the printed cells test, the entry lines test, the printed breaks
  # test, the furniture labels test, the grid lines test, the label blanks
  # test, the row labels test, the table edges test, the label runs test,
  # the leader labels test, the hint heads test and the option labels test
  # cover the steps the reference does not have, on hand-built pages.
  set(GRPARSE_FORM_KEYING_TESTS
    form-keying-units-test
    form-keying-parity-test
    form-keying-column-heads-test
    form-keying-printed-sides-test
    form-keying-printed-across-test
    form-keying-own-cell-test
    form-keying-parts-test
    form-keying-option-entry-test
    form-keying-numbered-lines-test
    form-keying-printed-cells-test
    form-keying-entry-lines-test
    form-keying-printed-breaks-test
    form-keying-furniture-labels-test
    form-keying-grid-lines-test
    form-keying-label-blanks-test
    form-keying-row-labels-test
    form-keying-table-edges-test
    form-keying-label-runs-test
    form-keying-compact-program-test
    form-keying-leader-labels-test
    form-keying-hint-heads-test
    form-keying-option-labels-test
    form-keying-first-lines-test
    form-keying-numbered-boxes-test
    form-keying-line-end-boxes-test)
  foreach(test_name IN LISTS GRPARSE_FORM_KEYING_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  target_link_libraries(form-keying-parity-test PRIVATE miniz)
  add_dependencies(grparse-tests ${GRPARSE_FORM_KEYING_TESTS})
  set_tests_properties(${GRPARSE_FORM_KEYING_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)
  set_tests_properties(form-keying-parity-test PROPERTIES
    ENVIRONMENT "GRPARSE_FORM_KEYING_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/tests/form_keying/fixtures")
endif()
