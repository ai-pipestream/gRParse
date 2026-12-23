#pragma once

// Every case of document-render-test, by the file that holds it.
// tests/document_render_test.cpp runs them in one process, in its order.

namespace document_render_test {

// markdown_cases.cpp
void verify_markdown_renders_every_item_type();
void verify_markdown_reconstructs_grid_from_flat_cells();
void verify_markdown_multiline_cells_stay_single_line();
void verify_markdown_flattens_stacked_column_headers();
void verify_image_uris_are_never_dereferenced();
void verify_markdown_header_rows_follow_docling_core_2_102();
void verify_markdown_caption_placement();
void verify_markdown_compact_tables();
void verify_markdown_escaping_marker_and_formatting_rules();
void verify_markdown_custom_meta_field_order();
void verify_markdown_image_export_modes();
void verify_markdown_page_break_placeholder();

// grid_bound_cases.cpp
void verify_oversized_table_dimensions_are_bounded();
void verify_document_grid_budget_is_shared();
void verify_every_grid_renderer_reports_what_it_left_out();
void verify_spanned_cell_output_is_bounded();
void verify_jagged_wire_grid_is_bounded();

// markup_cases.cpp
void verify_html_renders_structure_and_escapes();
void verify_non_body_layers_are_excluded();
void verify_captions_render_once();
void verify_picture_descriptions_surface_in_exports();
void verify_doctags_renders_every_item_type();
void verify_doctags_otsl_spans_and_locations();
void verify_doclang_renders_grpc_xml_vocabulary();
void verify_doclang_escapes_xml_content();
void verify_doclang_replaces_non_xml_characters();
void verify_vtt_renders_timed_cues();

// structured_cases.cpp
void verify_split_page_assigns_by_provenance();
void verify_split_page_without_provenance_is_one_page();
void verify_yaml_matches_json_structure();
void verify_yaml_keeps_string_scalars();
void verify_empty_document_renders();
void verify_json_preserves_field_names_and_round_trips();
void verify_json_round_trips_opennlp_analysis();
void verify_json_round_trips_typed_opennlp_annotations();

}  // namespace document_render_test
