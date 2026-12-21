# The geometric form field keying in the parse path (#561): the sources that
# read a page of a finished Document for src/form_keying (cmake/FormKeying.cmake),
# ask the PDF backend for what is printed on it, and write the keyed fields
# back into the document. They are part of grparse_core; this file lists
# them and their tests in one place.
target_sources(grparse_core PRIVATE
  src/document_tree_edit.cpp
  src/form_area_lines.cpp
  src/form_box_grid.cpp
  src/form_braced_lines.cpp
  src/form_cell_heads.cpp
  src/form_keying_checkbox_blocks.cpp
  src/form_keying_fields.cpp
  src/form_keying_fold.cpp
  src/form_keying_limits.cpp
  src/form_keying_lines.cpp
  src/form_keying_page.cpp
  src/form_keying_tables.cpp
  src/form_leader_ends.cpp
  src/form_line_ends.cpp
  src/form_page_body.cpp
  src/form_page_items.cpp
  src/pdf_form_geometric.cpp
  src/pdf_form_items.cpp
  src/pdf_form_page_content.cpp)

if(BUILD_TESTING)
  # Hand-built pages and random-page index checks: the tree edits, the
  # printed lines of an item, form areas taken apart, blocks cut at a leader,
  # line ends joined, braced lines and cell heads joined, words printed
  # inside fields, labels and fields in one printed cell, lines a printed
  # rule parts, the lines of one entry, a label among the page furniture,
  # the lines of a grid, a blank after its label, checkbox blocks, the page
  # reader, the fold, a page past the fold's bounds left unread, the grid
  # that finds a page's boxes near a box, the four form-keying indexes
  # against plain scans on random pages, and the backend call for a page's
  # text cells and painted paths against an in-process backend.
  set(GRPARSE_FORM_KEYING_FOLD_TESTS
    document-tree-edit-test
    form-area-lines-test
    form-box-grid-test
    form-braced-lines-test
    form-cell-heads-test
    form-checkbox-words-test
    form-entry-lines-test
    form-first-lines-test
    form-furniture-labels-test
    form-grid-lines-test
    form-hint-heads-test
    form-keying-checkbox-blocks-test
    form-keying-indexes-test
    form-keying-lines-test
    form-keying-page-test
    form-label-blanks-test
    form-label-runs-test
    form-leader-labels-test
    form-leader-ends-test
    form-line-end-boxes-test
    form-line-ends-test
    form-numbered-boxes-test
    form-option-labels-test
    form-page-body-test
    form-page-limit-test
    form-printed-breaks-test
    form-printed-cells-test
    form-printed-words-test
    form-row-labels-test
    form-table-edges-test
    pdf-form-geometric-test
    pdf-form-page-content-test)
  foreach(test_name IN LISTS GRPARSE_FORM_KEYING_FOLD_TESTS)
    string(REPLACE "-" "_" test_source "${test_name}")
    add_executable(${test_name} "tests/${test_source}.cpp")
    target_include_directories(${test_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(${test_name} PRIVATE grparse_core grparse_flags)
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  add_dependencies(grparse-tests ${GRPARSE_FORM_KEYING_FOLD_TESTS})
  set_tests_properties(${GRPARSE_FORM_KEYING_FOLD_TESTS} PROPERTIES
    TIMEOUT ${GRPARSE_TEST_TIMEOUT} LABELS grparse)

  # Real forms: what 13 parses had in hand when they reached the keying,
  # recorded under tests/form_keying/real_forms, goes through the same fetch
  # and fold again, and the key of every field is compared with the table
  # there. 27 pages of integer programs: a few seconds on a quiet
  # machine, so the time limit is wider than the other tests'.
  add_executable(form-keying-real-forms-test tests/form_keying_real_forms_test.cpp)
  target_include_directories(form-keying-real-forms-test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_link_libraries(form-keying-real-forms-test PRIVATE grparse_core grparse_flags miniz)
  add_test(NAME form-keying-real-forms-test COMMAND form-keying-real-forms-test)
  add_dependencies(grparse-tests form-keying-real-forms-test)
  set_tests_properties(form-keying-real-forms-test PROPERTIES
    TIMEOUT 900 LABELS grparse
    ENVIRONMENT
    "GRPARSE_FORM_KEYING_REAL_FORMS=${CMAKE_CURRENT_SOURCE_DIR}/tests/form_keying/real_forms")
endif()
