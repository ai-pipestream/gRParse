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
void some_lines_of_a_box_are_not_all_of_it();
void a_text_of_a_line_and_a_bit_may_have_two();
void the_lines_of_an_address_are_not_equally_long();
void links_around_an_address_are_not_on_it();
void the_link_of_an_address_can_come_in_pieces();
void a_page_with_a_million_links_on_its_addresses_gives_them_none();
void the_last_link_of_a_page_counts_like_the_others();
void an_address_with_two_targets_has_no_link();
void a_word_in_a_narrow_column_is_on_all_its_lines();
void a_line_is_as_high_on_a_page_of_any_shape();

// cell_cases.cpp
void a_cell_is_linked_when_its_words_are_certain();
void a_high_link_on_one_line_of_a_cell_is_not_on_the_others();
void a_cell_may_be_wider_than_its_words();
void a_raised_number_behind_a_lone_word_has_its_own_link();
void a_raised_number_may_be_above_the_middle_of_its_line();
void a_link_on_a_line_is_not_on_the_large_letters_under_it();
void a_raised_number_is_in_the_nearest_line_under_it();
void every_copy_of_a_cell_has_its_links();

}  // namespace pdf_links_test
