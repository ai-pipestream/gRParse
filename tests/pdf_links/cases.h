#pragma once

// The cases of pdf-links-test that have a file of their own. They run together
// with those of tests/pdf_links_test.cpp, in its order.

namespace pdf_links_test {

// line_cases.cpp
void a_word_broken_over_two_lines_is_linked_as_one();
void a_page_in_larger_letters_has_no_broken_words();
void a_word_split_over_two_crooked_lines_is_in_both();
void a_lone_word_that_does_not_fit_in_a_line_is_broken();
void a_paragraph_in_one_box_is_linked_as_a_whole();

// cell_cases.cpp
void a_cell_is_linked_when_its_words_are_certain();
void a_raised_number_behind_a_lone_word_has_its_own_link();
void every_copy_of_a_cell_has_its_links();

}  // namespace pdf_links_test
