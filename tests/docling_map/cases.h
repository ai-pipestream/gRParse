#pragma once

// Every case of docling-map-test, by the file that holds it.
// tests/docling_map_test.cpp runs them in one process, in its order.

namespace docling_map_test {

// document_cases.cpp
void verify_fresh_mapper_builds_valid_skeleton();
void verify_document_info_maps_identity_and_pages();
void verify_unknown_extension_falls_back_to_octet_stream();
void verify_status_finishes_and_keeps_warnings();
void verify_unset_event_is_ignored();
void verify_metadata_maps_name_language_and_fields();
void verify_take_moves_the_document_out();
void verify_a_stored_epoch_is_kept_and_an_unset_one_stays_unset();

// page_cases.cpp
void verify_header_footer_lands_in_furniture();
void verify_per_page_style();
void verify_page_number_restart_labels_pages();
void verify_header_footer_objects_are_furniture();

// text_cases.cpp
void verify_paragraph_classification();
void verify_line_prov_is_page_local_with_charspans();
void verify_unknown_page_rect_warns_instead_of_stamping_silently();
void verify_caret_prov_fallback_and_unresolved_page();
void verify_uniform_formatting_and_hyperlinks();
void verify_slide_titles_after_the_first_are_section_headings();

// picture_cases.cpp
void verify_inline_pictures_take_their_anchor_paragraphs_place();
void verify_unanchored_picture_still_trails_the_body();

// inline_formula_cases.cpp
void verify_a_formula_in_a_line_stands_between_its_text();
void verify_a_formula_in_a_list_item_stands_under_it();
void verify_a_heading_keeps_its_text_whole_beside_its_formula();
void verify_a_formula_in_a_cell_is_in_the_cells_text();
void verify_a_mark_for_a_picture_changes_nothing();

// table_cases.cpp
void verify_table_fold_grid_and_off_grid_cells();
void verify_a_merged_cell_keeps_its_spans_in_the_grid();
void verify_out_of_grid_cell_offsets_do_not_write_the_grid();
void verify_huge_grid_keeps_cells_only();
void verify_tables_in_cells_fold_under_their_table();

// sheet_cases.cpp
void verify_sheet_rows_fold_into_the_sheet_table();
void verify_row_for_unknown_sheet_is_dropped();
void verify_hidden_sheet_maps_to_invisible_layer();
void verify_sheet_header_rows_are_marked();
void verify_embedded_workbook_keeps_every_sheet();

// chart_place_cases.cpp
void verify_sheet_chart_pairs_with_its_embedded_object();
void verify_sheet_chart_without_object_folds_the_sheet_cells();
void verify_unplaced_chart_flushes_under_its_sheet_at_the_end();
void verify_slide_ole_shape_places_the_chart();
void verify_writer_chart_binds_on_arrival();

// chart_data_cases.cpp
void verify_every_pie_series_keeps_an_annotation();
void verify_every_scatter_series_keeps_its_own_annotation();
void verify_chart_tabular_projection_is_typed();
void verify_a_chart_with_only_its_table_is_bound_to_it();

// gap_cases.cpp
void verify_every_extraction_gap_of_a_text_document_is_a_typed_warning();
void verify_sheet_and_slide_gaps_are_typed_warnings();
void verify_incomplete_items_that_do_not_add_up_are_reported();

// integrity_cases.cpp
void verify_integrity_errors_flag_broken_references();
void verify_integrity_errors_cover_the_form_arenas();

// typed_value_cases.cpp
void verify_typed_values_have_typed_homes();
void verify_wire_fields_reach_the_document();

}  // namespace docling_map_test
