# The geometric form field keying in the parse path (#561): the sources that
# read a page of a finished Document for src/form_keying (cmake/FormKeying.cmake),
# ask the PDF backend for what is printed on it, and write the keyed fields
# back into the document. They are part of grparse_core; this file lists
# them and their tests in one place.
target_sources(grparse_core PRIVATE
  src/document_tree_edit.cpp
  src/form_area_lines.cpp
  src/form_keying_checkbox_blocks.cpp
  src/form_keying_fields.cpp
  src/form_keying_fold.cpp
  src/form_keying_lines.cpp
  src/form_keying_page.cpp
  src/form_keying_tables.cpp
  src/form_line_ends.cpp
  src/pdf_form_geometric.cpp
  src/pdf_form_items.cpp
  src/pdf_form_page_content.cpp)

if(BUILD_TESTING)
  # Hand-built pages: the tree edits, the printed lines of an item, form
  # areas taken apart, line ends joined, checkbox blocks, the page reader,
  # the fold, and the backend call for a page's text cells and painted paths
  # against an in-process backend.
  set(GRPARSE_FORM_KEYING_FOLD_TESTS
    document-tree-edit-test
    form-area-lines-test
    form-keying-checkbox-blocks-test
    form-keying-lines-test
    form-keying-page-test
    form-line-ends-test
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
endif()
