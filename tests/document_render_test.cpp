//
// The cases are in tests/document_render/; this file runs them, in this order.

#include "document_render/cases.h"
#include "support/check.h"

using namespace document_render_test;

int main() {
  return grparse_test::run_test_main("document-render-test", {
      verify_markdown_renders_every_item_type,
      verify_markdown_reconstructs_grid_from_flat_cells,
      verify_oversized_table_dimensions_are_bounded,
      verify_document_grid_budget_is_shared,
      verify_every_grid_renderer_reports_what_it_left_out,
      verify_spanned_cell_output_is_bounded,
      verify_jagged_wire_grid_is_bounded,
      verify_markdown_multiline_cells_stay_single_line,
      verify_markdown_flattens_stacked_column_headers,
      verify_markdown_header_rows_follow_docling_core_2_102,
      verify_image_uris_are_never_dereferenced,
      verify_markdown_compact_tables,
      verify_markdown_caption_placement,
      verify_markdown_page_break_placeholder,
      verify_markdown_escaping_marker_and_formatting_rules,
      verify_markdown_custom_meta_field_order,
      verify_html_renders_structure_and_escapes,
      verify_non_body_layers_are_excluded,
      verify_captions_render_once,
      verify_picture_descriptions_surface_in_exports,
      verify_markdown_image_export_modes,
      verify_doctags_renders_every_item_type,
      verify_doctags_otsl_spans_and_locations,
      verify_doclang_renders_grpc_xml_vocabulary,
      verify_doclang_escapes_xml_content,
      verify_doclang_replaces_non_xml_characters,
      verify_vtt_renders_timed_cues,
      verify_split_page_assigns_by_provenance,
      verify_split_page_without_provenance_is_one_page,
      verify_yaml_matches_json_structure,
      verify_yaml_keeps_string_scalars,
      verify_empty_document_renders,
      verify_json_preserves_field_names_and_round_trips,
      verify_json_round_trips_opennlp_analysis,
      verify_json_round_trips_typed_opennlp_annotations,
  });
}
