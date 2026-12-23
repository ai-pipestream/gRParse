//
// The cases are in tests/document_assembly/; this file runs them, in this order.

#include "document_assembly/cases.h"
#include "support/check.h"

using namespace document_assembly_test;

// A chart's words are the picture's content: each label (words along one
int main() {
  return grparse_test::run_test_main("document-assembly-test", {
      verify_contract_shape,
      verify_offsets_and_provenance,
      verify_whitespace_only_line_is_no_item,
      verify_layout_regions_map_labels_and_emit_items,
      verify_unknown_region_label_falls_back_loudly,
      verify_source_warnings_reach_the_folds_caller,
      verify_a_cut_off_structure_decode_is_a_typed_warning_on_its_table,
      verify_every_region_label_reaches_the_document,
      verify_headers_and_footers_are_furniture,
      verify_structured_cells_override_geometry,
      verify_captured_figure_bytes_become_image_refs,
      verify_page_preview_becomes_page_image,
      verify_barcode_payloads_become_typed_annotations,
      verify_a_decoded_qr_is_exactly_one_typed_annotation,
      verify_items_carry_collector_sources,
      verify_region_lines_merge_into_one_item,
      verify_unclaimed_table_line_stays_body_text,
      verify_captions_attach_to_nearest_float,
      verify_claimed_captions_are_listed_by_their_float,
      verify_section_header_levels,
      verify_numbered_section_header_levels,
      verify_rotated_lines_keep_their_quad,
      verify_body_order_and_column_anchoring,
      verify_lonely_floats_anchor_by_their_top_edge,
      verify_recovered_rotation_reaches_page_quality,
      verify_a_failed_sharper_render_is_a_typed_warning,
      verify_list_items_join_a_list_group,
      verify_derived_offsets_match_the_assembled_rows,
      verify_ledger_amount_in_a_nested_box_lands_in_its_cell,
      verify_ledger_detected_twice_reads_as_one_table,
      verify_page_sized_picture_over_a_ledger_is_dropped,
  });
}
