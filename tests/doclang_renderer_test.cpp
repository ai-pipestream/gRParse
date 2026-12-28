// The DocLang XML export, unit by unit: the root element, the vocabulary each
// item maps to, list ordinals and nesting depth, table spans and gaps, the
// picture element with and without a description, and the comments the
// unserved arenas leave, the image modes and the namespace switch of
// DoclangOptions, and the DocLang archive's members (OPC parts, assets/,
// pages/) read back out of the ZIP.  Whole-document parity for the same
// renderer lives in document_render_test.cpp; these cases pin the pieces
// that file does not reach.
//
// The cases are in tests/doclang_renderer/; this file runs them, in this order.

#include "doclang_renderer/cases.h"
#include "support/check.h"

using namespace doclang_renderer_test;

int main() {
  return grparse_test::run_test_main("doclang-renderer-test", "ok", {
      verify_an_empty_document_is_the_bare_root,
      verify_each_text_variant_takes_its_own_element,
      verify_code_carries_its_language_only_when_it_has_one,
      verify_lists_number_only_when_they_are_ordered,
      verify_a_nested_list_indents_one_level_further,
      verify_an_empty_list_group_still_writes_its_element,
      verify_tables_carry_spans_gaps_and_header_cells,
      verify_a_rich_cell_renders_its_blocks_inside_the_cell,
      verify_a_table_with_no_grid_writes_only_its_caption,
      verify_a_linked_caption_takes_the_block_form,
      verify_every_caption_is_kept,
      verify_a_linked_table_caption_normalizes_its_href,
      verify_a_picture_element_states_its_uri_and_description,
      verify_the_unserved_arenas_leave_a_comment,
      verify_content_and_attributes_are_xml_escaped,
      verify_a_transparent_group_adds_no_element_and_no_indent,
      verify_a_host_renders_its_inline_runs_inside_its_element,
      verify_a_body_inline_group_folds_into_one_paragraph,
      verify_inline_runs_keep_their_own_spaces,
      verify_a_host_text_is_spaced_from_its_runs,
      verify_float_footnotes_render_after_their_float_with_nested_content,
      verify_float_captions_keep_their_nested_content,
      verify_nested_content_is_xml_escaped,
      verify_lists_keep_their_nested_blocks,
      verify_a_rich_cell_keeps_hosts_and_satellites,
      verify_an_excluded_float_leaves_its_satellites_to_the_body,
      verify_later_inline_groups_of_a_text_host_are_wrapped,
      verify_inline_group_after_plain_child_of_textless_host_stays_nested,
      verify_doclang_image_modes,
      verify_doclang_namespace_switch,
      verify_images_held_as_bytes_render_the_same,
      verify_dclx_is_a_zip_with_document_xml,
      verify_dclx_referenced_stores_assets_and_pages,
      verify_dclx_placeholder_keeps_pages_only,
      verify_dclx_rejects_embedded,
      verify_dclx_namespace_switch,
      verify_dclx_transcodes_other_formats_to_png,
      verify_embedded_crop_honors_pixel_cap,
      verify_multi_provenance_text_leaves_document_unchanged,
  });
}
