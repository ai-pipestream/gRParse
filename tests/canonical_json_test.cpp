// The cases are in tests/canonical_json/; this file runs them, in this order.

#include "canonical_json/cases.h"
#include "support/check.h"

using namespace canonical_json_test;

int main() {
  return grparse_test::run_test_main("canonical-json-test", {
      verify_double_formatting_matches_reference_repr,
      verify_integral_decimal_is_exact,
      verify_ascii_escaping_matches_reference_dump,
      verify_empty_document_layout_and_identity,
      verify_identity_header_is_constant,
      verify_text_variants_flatten_with_subclass_members,
      verify_generic_arm_dispatches_on_label,
      verify_code_item_inlined_base_flattens,
      verify_prov_charspan_and_coord_origins,
      verify_table_grid_spans_headers_and_rich_cells,
      verify_picture_meta_and_annotations,
      verify_key_value_graphs,
      verify_track_sources_and_collector_dropping,
      verify_meta_suppression_and_defaults,
      verify_custom_field_rekeying_and_values,
      verify_field_arenas_suppressed_when_empty,
      verify_pages_dump_in_numeric_order,
      verify_origin_and_raw_label_states,
      verify_text_label_raw_exports_verbatim,
      verify_bboxes_clamp_to_their_page,
      verify_typed_barcodes_project_into_meta,
      verify_ordered_list_groups_relabel_to_list,
      verify_misplaced_list_items_migrate_into_a_group,
      verify_clean_documents_render_unnormalized,
      verify_concurrent_renders_share_one_document,
      verify_double_formatting_round_trips,
      verify_escape_fast_path_equivalence,
  });
}
