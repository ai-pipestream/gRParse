#pragma once

// Every case of canonical-json-test, by the file that holds it.
// tests/canonical_json_test.cpp runs them in one process, in its order.

namespace canonical_json_test {

// value_cases.cpp
void verify_double_formatting_matches_reference_repr();
void verify_integral_decimal_is_exact();
void verify_ascii_escaping_matches_reference_dump();
void verify_double_formatting_round_trips();
void verify_escape_fast_path_equivalence();

// item_cases.cpp
void verify_text_variants_flatten_with_subclass_members();
void verify_generic_arm_dispatches_on_label();
void verify_code_item_inlined_base_flattens();
void verify_prov_charspan_and_coord_origins();
void verify_table_grid_spans_headers_and_rich_cells();
void verify_picture_meta_and_annotations();
void verify_key_value_graphs();
void verify_track_sources_and_collector_dropping();
void verify_meta_suppression_and_defaults();
void verify_custom_field_rekeying_and_values();
void verify_text_label_raw_exports_verbatim();
void verify_bboxes_clamp_to_their_page();
void verify_typed_barcodes_project_into_meta();

// document_cases.cpp
void verify_empty_document_layout_and_identity();
void verify_identity_header_is_constant();
void verify_field_arenas_suppressed_when_empty();
void verify_pages_dump_in_numeric_order();
void verify_origin_and_raw_label_states();
void verify_ordered_list_groups_relabel_to_list();
void verify_misplaced_list_items_migrate_into_a_group();
void verify_clean_documents_render_unnormalized();
void verify_concurrent_renders_share_one_document();

}  // namespace canonical_json_test
