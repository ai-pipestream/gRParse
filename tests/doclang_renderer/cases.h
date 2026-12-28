#pragma once

// Every case of doclang-renderer-test, by the file that holds it.
// tests/doclang_renderer_test.cpp runs them in one process, in its order.

namespace doclang_renderer_test {

// element_cases.cpp
void verify_an_empty_document_is_the_bare_root();
void verify_each_text_variant_takes_its_own_element();
void verify_code_carries_its_language_only_when_it_has_one();
void verify_lists_number_only_when_they_are_ordered();
void verify_a_nested_list_indents_one_level_further();
void verify_an_empty_list_group_still_writes_its_element();
void verify_tables_carry_spans_gaps_and_header_cells();
void verify_a_table_with_no_grid_writes_only_its_caption();
void verify_a_rich_cell_renders_its_blocks_inside_the_cell();
void verify_every_caption_is_kept();
void verify_a_linked_caption_takes_the_block_form();
void verify_a_linked_table_caption_normalizes_its_href();
void verify_a_picture_element_states_its_uri_and_description();
void verify_the_unserved_arenas_leave_a_comment();
void verify_content_and_attributes_are_xml_escaped();
void verify_a_transparent_group_adds_no_element_and_no_indent();

// nested_cases.cpp
void verify_a_host_renders_its_inline_runs_inside_its_element();
void verify_a_body_inline_group_folds_into_one_paragraph();
void verify_inline_runs_keep_their_own_spaces();
void verify_a_host_text_is_spaced_from_its_runs();
void verify_float_footnotes_render_after_their_float_with_nested_content();
void verify_float_captions_keep_their_nested_content();
void verify_nested_content_is_xml_escaped();
void verify_lists_keep_their_nested_blocks();
void verify_a_rich_cell_keeps_hosts_and_satellites();
void verify_an_excluded_float_leaves_its_satellites_to_the_body();
void verify_later_inline_groups_of_a_text_host_are_wrapped();
void verify_inline_group_after_plain_child_of_textless_host_stays_nested();
void verify_multi_provenance_text_leaves_document_unchanged();

// archive_cases.cpp
void verify_doclang_image_modes();
void verify_embedded_crop_honors_pixel_cap();
void verify_doclang_namespace_switch();
void verify_images_held_as_bytes_render_the_same();
void verify_dclx_is_a_zip_with_document_xml();
void verify_dclx_referenced_stores_assets_and_pages();
void verify_dclx_placeholder_keeps_pages_only();
void verify_dclx_rejects_embedded();
void verify_dclx_namespace_switch();
void verify_dclx_transcodes_other_formats_to_png();

}  // namespace doclang_renderer_test
