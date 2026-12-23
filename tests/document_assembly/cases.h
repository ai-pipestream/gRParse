#pragma once

// Every case of document-assembly-test, by the file that holds it.
// tests/document_assembly_test.cpp runs them in one process, in its order.

namespace document_assembly_test {

// text_assembly_cases.cpp
void verify_contract_shape();
void verify_offsets_and_provenance();
void verify_whitespace_only_line_is_no_item();
void verify_layout_regions_map_labels_and_emit_items();
void verify_unknown_region_label_falls_back_loudly();
void verify_every_region_label_reaches_the_document();
void verify_headers_and_footers_are_furniture();
void verify_items_carry_collector_sources();
void verify_region_lines_merge_into_one_item();
void verify_section_header_levels();
void verify_numbered_section_header_levels();
void verify_rotated_lines_keep_their_quad();
void verify_body_order_and_column_anchoring();
void verify_lonely_floats_anchor_by_their_top_edge();
void verify_recovered_rotation_reaches_page_quality();
void verify_a_failed_sharper_render_is_a_typed_warning();
void verify_list_items_join_a_list_group();
void verify_source_warnings_reach_the_folds_caller();

// float_assembly_cases.cpp
void verify_structured_cells_override_geometry();
void verify_a_cut_off_structure_decode_is_a_typed_warning_on_its_table();
void verify_captured_figure_bytes_become_image_refs();
void verify_page_preview_becomes_page_image();
void verify_a_decoded_qr_is_exactly_one_typed_annotation();
void verify_barcode_payloads_become_typed_annotations();
void verify_unclaimed_table_line_stays_body_text();
void verify_captions_attach_to_nearest_float();
void verify_claimed_captions_are_listed_by_their_float();
void verify_derived_offsets_match_the_assembled_rows();
void verify_ledger_amount_in_a_nested_box_lands_in_its_cell();
void verify_ledger_detected_twice_reads_as_one_table();
void verify_page_sized_picture_over_a_ledger_is_dropped();

}  // namespace document_assembly_test
