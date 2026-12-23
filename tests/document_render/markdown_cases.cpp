// The markdown export.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>
#include <vector>

#include "grparse/document_render.h"
#include "../../src/render/picture_image.h"
#include "support/check.h"

namespace document_render_test {

void verify_markdown_renders_every_item_type() {
  const std::string markdown = grparse::render_markdown(rich_document());
  const std::string expected =
      "# Quarterly Report\n"
      "\n"
      "## Overview\n"
      "\n"
      "Plain body text.\n"
      "\n"
      "- alpha\n"
      "- beta\n"
      // The nested group carries the ordered-list label, which the load
      // normalization rewrites to a plain list group exactly like the
      // reference load does: its items stay one level deep. The unset proto
      // marker means the model-default dash, so enumeration does not number
      // them (numbering requires an explicitly empty marker).
      "    - one\n"
      "    - two\n"
      "\n"
      "Fuel table\n"
      "\n"
      "| Fuel   |   Rate&#124;Unit |\n"
      "|--------|------------------|\n"
      "| Diesel |              0.9 |\n"
      "\n"
      "```python\nprint('hi')\n```\n"
      "\n"
      "$$E = mc^2$$\n"
      "\n"
      "A chart\n"
      "\n"
      "<!-- image -->\n"
      "\n"
      "<!-- image -->\n"
      "\n"
      "- [x] Done\n"
      "\n"
      "<!-- missing-key-value-item -->";
  require(markdown == expected,
          "markdown export differs from the docling-parity expectation:\n" + markdown);
}

void verify_markdown_reconstructs_grid_from_flat_cells() {
  docv1::Document document = base_document("cells.pdf");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(2);
  // Flat cells only, deliberately out of order and with one position left
  // uncovered; the renderer must place by offsets and blank the hole.
  auto* south_east = data->add_table_cells();
  south_east->set_text("d");
  south_east->set_start_row_offset_idx(1);
  south_east->set_end_row_offset_idx(2);
  south_east->set_start_col_offset_idx(1);
  south_east->set_end_col_offset_idx(2);
  auto* north_west = data->add_table_cells();
  north_west->set_text("a");
  north_west->set_column_header(true);
  north_west->set_end_row_offset_idx(1);
  north_west->set_end_col_offset_idx(1);
  auto* north_east = data->add_table_cells();
  north_east->set_text("b");
  north_east->set_column_header(true);
  north_east->set_start_col_offset_idx(1);
  north_east->set_end_row_offset_idx(1);
  north_east->set_end_col_offset_idx(2);

  const std::string markdown = grparse::render_markdown(document);
  require(markdown == "| a   | b   |\n|-----|-----|\n|     | d   |",
          "flat-cell table reconstruction differs:\n" + markdown);
}

void verify_markdown_multiline_cells_stay_single_line() {
  docv1::Document document = base_document("multiline.pdf");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(1);
  data->set_num_cols(1);
  grid_cell(data, data->add_grid(), "first\nsecond", true, 0, 0);
  const std::string markdown = grparse::render_markdown(document);
  require(markdown == "| first second   |\n|----------------|",
          "cell newlines must collapse to spaces:\n" + markdown);
}

// docling-core 2.96's header-row rule: the header block is the leading run
// of rows on which a column_header cell starts, flattened per column with
// " - "; a header that spans two rows is not repeated into itself; a table
// whose header flags start below row 0 keeps every row in the body.
void verify_markdown_flattens_stacked_column_headers() {
  docv1::Document document = base_document("stacked.pdf");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(3);
  data->set_num_cols(2);
  auto* first = data->add_grid();
  grid_cell(data, first, "Engine", true, 0, 0, 2, 1);
  grid_cell(data, first, "native backend", true, 0, 1);
  auto* second = data->add_grid();
  grid_cell(data, second, "TTS", true, 1, 1);
  auto* third = data->add_grid();
  grid_cell(data, third, "x", false, 2, 0);
  grid_cell(data, third, "1", false, 2, 1);

  const std::string markdown = grparse::render_markdown(document);
  require(markdown == "| Engine   |   native backend - TTS |\n"
                      "|----------|------------------------|\n"
                      "| x        |                      1 |",
          "stacked header flattening differs:\n" + markdown);

  docv1::Document late = base_document("late.pdf");
  auto* late_data = add_table(&late, "#/body")->mutable_data();
  late_data->set_num_rows(2);
  late_data->set_num_cols(1);
  grid_cell(late_data, late_data->add_grid(), "note", false, 0, 0);
  grid_cell(late_data, late_data->add_grid(), "Header", true, 1, 0);
  const std::string late_markdown = grparse::render_markdown(late);
  require(late_markdown == "|        |\n|--------|\n| note   |\n| Header |",
          "header flags below row 0 must leave every row in the body:\n" + late_markdown);
}

// A client document's image uri is data, never a path to open: only a
// data: URI decodes to bytes; a file URI, an absolute path and a relative
// path come back as nothing, so referenced output keeps the uri as text.
void verify_image_uris_are_never_dereferenced() {
  for (const std::string uri : {"file:///etc/hostname", "file://localhost/etc/hostname",
                                "/etc/hostname", "../../etc/hostname", "images/a.png",
                                "https://example.org/a.png"}) {
    docv1::ImageRef reference;
    reference.set_uri(uri);
    require(!grparse::render::held_encoded_image(reference).has_value(),
            "not decoded as image bytes: " + uri);
  }
  docv1::ImageRef embedded;
  embedded.set_uri("data:image/png;base64,iVBORw0KGgo=");
  require(grparse::render::held_encoded_image(embedded).has_value(),
          "a data URI still decodes");
  docv1::ImageRef held;
  held.set_mimetype("image/png");
  held.set_data(std::string("\x89PNG\r\n\x1a\n", 8));
  const auto encoded = grparse::render::held_encoded_image(held);
  require(encoded.has_value() && encoded->extension == "png" && encoded->bytes == held.data(),
          "bytes in the data field are the image, under their declared type");
}

// docling-core 2.102 header-row rule (#767). Each expected string is what
// docling-core 2.103.0 DoclingDocument.export_to_markdown() prints for the
// same cells (receipt: docs/receipts/feat-parity-core-2.103-slim-2.140/).
void verify_markdown_header_rows_follow_docling_core_2_102() {
  struct Case {
    std::string name;
    std::vector<std::vector<std::pair<std::string, bool>>> rows;
    std::string expected;
  };
  const std::vector<Case> cases{
      {"row labels flagged in the leading column",
       {{{"", true}, {"2024", true}, {"2025", true}},
        {{"Revenue", true}, {"10", false}, {"20", false}},
        {{"Cost", true}, {"5", false}, {"6", false}}},
       "|         |   2024 |   2025 |\n|---------|--------|--------|\n"
       "| Revenue |     10 |     20 |\n| Cost    |      5 |      6 |"},
      {"an unflagged row label beside a stacked header",
       {{{"Region", true}, {"Q1", true}}, {{"North", false}, {"7", true}}, {{"South", false}, {"9", false}}},
       "| Region - North   |   Q1 - 7 |\n|------------------|----------|\n| South            |        9 |"},
      {"a fully flagged second header row",
       {{{"Region", true}, {"Q1", true}}, {{"", true}, {"units", true}}, {{"South", false}, {"9", false}}},
       "| Region   |   Q1 - units |\n|----------|--------------|\n| South    |            9 |"},
      {"a partially flagged first row",
       {{{"Name", true}, {"Score", false}}, {{"Ann", false}, {"3", false}}},
       "| Name   |   Score |\n|--------|---------|\n| Ann    |       3 |"},
      {"body text beside a flagged cell in row 1",
       {{{"Item", true}, {"Kind", true}, {"Qty", true}},
        {{"bolt", false}, {"sub", true}, {"42", false}},
        {{"nut", false}, {"hex", false}, {"7", false}}},
       "| Item   | Kind   |   Qty |\n|--------|--------|-------|\n"
       "| bolt   | sub    |    42 |\n| nut    | hex    |     7 |"},
  };
  for (const Case& c : cases) {
    docv1::Document document = base_document("header-rows.pdf");
    auto* data = add_table(&document, "#/body")->mutable_data();
    data->set_num_rows(static_cast<int>(c.rows.size()));
    data->set_num_cols(static_cast<int>(c.rows.front().size()));
    for (int row = 0; row < static_cast<int>(c.rows.size()); ++row) {
      auto* grid_row = data->add_grid();
      for (int col = 0; col < static_cast<int>(c.rows[row].size()); ++col) {
        grid_cell(data, grid_row, c.rows[row][col].first, c.rows[row][col].second, row, col);
      }
    }
    const std::string markdown = grparse::render_markdown(document);
    require(markdown == c.expected, c.name + ": markdown differs from docling-core 2.103.0:\n" +
                                        markdown + "\nexpected:\n" + c.expected);
  }
}

void verify_markdown_caption_placement() {
  auto with_page = [](docv1::Document* document) {
    auto* page = &(*document->mutable_pages())[1];
    page->set_page_no(1);
    page->mutable_size()->set_width(100);
    page->mutable_size()->set_height(200);
  };
  auto box = [](docv1::ProvenanceItem* prov, double t, double b, docv1::CoordOrigin origin) {
    prov->set_page_no(1);
    auto* bbox = prov->mutable_bbox();
    bbox->set_l(0);
    bbox->set_r(10);
    bbox->set_t(t);
    bbox->set_b(b);
    bbox->set_coord_origin(origin);
  };

  docv1::Document below = base_document("caption-below.pdf");
  with_page(&below);
  auto* figure = add_picture(&below, "#/body", "fig.png");
  const std::string caption = add_caption(&below, figure->self_ref(), "THE CAPTION");
  figure->add_captions()->set_ref(caption);
  box(figure->add_prov(), 50, 100, docv1::COORD_ORIGIN_TOPLEFT);
  box(below.mutable_texts(below.texts_size() - 1)->mutable_text()->mutable_base()->add_prov(),
      150, 170, docv1::COORD_ORIGIN_TOPLEFT);

  grparse::MarkdownOptions layout;
  layout.caption_placement = grparse::MarkdownOptions::CaptionPlacement::kLayout;
  const std::string laid_out = grparse::render_markdown(below, layout);
  require(laid_out.find("<!-- image -->") < laid_out.find("THE CAPTION"),
          "a caption centered below the picture follows it:\n" + laid_out);
  const std::string standard = grparse::render_markdown(below);
  require(standard.find("THE CAPTION") < standard.find("<!-- image -->"),
          "standard order keeps the picture caption first:\n" + standard);

  docv1::Document unplaced = base_document("caption-unplaced.pdf");
  auto* bare = add_picture(&unplaced, "#/body", "fig.png");
  bare->add_captions()->set_ref(add_caption(&unplaced, bare->self_ref(), "THE CAPTION"));
  const std::string fallback = grparse::render_markdown(unplaced, layout);
  require(fallback.find("THE CAPTION") < fallback.find("<!-- image -->"),
          "layout without boxes keeps the standard picture order:\n" + fallback);
}

void verify_markdown_compact_tables() {
  docv1::Document document = base_document("compact.pdf");
  auto* data = add_table(&document, "#/body")->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(2);
  auto* head = data->add_grid();
  grid_cell(data, head, "name", true, 0, 0);
  grid_cell(data, head, "count", true, 0, 1);
  auto* body = data->add_grid();
  grid_cell(data, body, "alpha", false, 1, 0);
  grid_cell(data, body, "42", false, 1, 1);
  grparse::MarkdownOptions options;
  options.compact_tables = true;
  const std::string markdown = grparse::render_markdown(document, options);
  require(markdown == "| name | count |\n| - | - |\n| alpha | 42 |",
          "compact table differs:\n" + markdown);
  require(grparse::render_markdown(document) ==
              "| name   |   count |\n|--------|---------|\n| alpha  |      42 |",
          "the padded layout is unchanged when compact is off");
}

// The rules with the least margin for error: what escapes, what the
// formatting delimiters look like and in what order they nest, and how a list
// picks its marker and its indent. Every expectation here is the reference
// rendering of the same document, taken from the validation harness
// (scripts/validate_markdown.py).
void verify_markdown_escaping_marker_and_formatting_rules() {
  docv1::Document document = base_document("pins.pdf");

  const auto text_base = [&](const std::string& ref) -> docv1::TextItemBase* {
    const std::string prefix = "#/texts/";
    return document.mutable_texts(std::stoi(ref.substr(prefix.size())))
        ->mutable_text()
        ->mutable_base();
  };
  const auto list_item = [&](const std::string& ref) -> docv1::ListItem* {
    const std::string prefix = "#/texts/";
    return document.mutable_texts(std::stoi(ref.substr(prefix.size())))
        ->mutable_list_item();
  };

  // Underscores escape and the HTML specials escape, but an inline image
  // target is left verbatim so the URL survives.
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "snake_case and <b>a & b</b>");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "see ![alt_text](http://x/a_b.png) here");

  // Formatting wraps the escaped text, bold innermost; underline and the
  // scripts have no Markdown spelling and drop.
  const std::string bold = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_TEXT, "bold_text");
  text_base(bold)->mutable_formatting()->set_bold(true);
  const std::string both = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_TEXT, "both");
  text_base(both)->mutable_formatting()->set_bold(true);
  text_base(both)->mutable_formatting()->set_italic(true);
  const std::string marks = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                     docv1::DOC_ITEM_LABEL_TEXT, "marks");
  text_base(marks)->mutable_formatting()->set_strikethrough(true);
  text_base(marks)->mutable_formatting()->set_underline(true);
  text_base(marks)->mutable_formatting()->set_script(docv1::SCRIPT_SUPER);

  // The hyperlink wraps last and its target is normalized, not escaped.
  const std::string link = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_TEXT, "link_here");
  text_base(link)->set_hyperlink("https://EXAMPLE.com");

  // An already-valid marker stays as the whole marker; any other marker with
  // an alphanumeric in it rides behind a generated "-"; an item with no
  // marker of its own takes the model default "-". A nested group indents by
  // four spaces per level.
  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string starred = add_text(&document, list, docv1::BaseTextItem::kListItem,
                                       docv1::DOC_ITEM_LABEL_LIST_ITEM, "starred");
  list_item(starred)->set_marker("*");
  const std::string lettered = add_text(&document, list, docv1::BaseTextItem::kListItem,
                                        docv1::DOC_ITEM_LABEL_LIST_ITEM, "lettered");
  list_item(lettered)->set_marker("a)");
  add_text(&document, list, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "bulleted");
  const std::string sub = add_group(&document, list, docv1::GROUP_LABEL_LIST);
  add_text(&document, sub, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "deeper");

  // An enumerated item whose marker is present but empty is numbered by its
  // position in the group.
  const std::string enumerated = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string first = add_text(&document, enumerated,
                                     docv1::BaseTextItem::kListItem,
                                     docv1::DOC_ITEM_LABEL_LIST_ITEM, "first", 0, true);
  list_item(first)->set_marker("");
  const std::string second = add_text(&document, enumerated,
                                      docv1::BaseTextItem::kListItem,
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, "second", 0, true);
  list_item(second)->set_marker("");

  const std::string markdown = grparse::render_markdown(document);
  const std::string expected =
      "snake\\_case and &lt;b&gt;a &amp; b&lt;/b&gt;\n"
      "\n"
      "see ![alt_text](http://x/a_b.png) here\n"
      "\n"
      "**bold\\_text**\n"
      "\n"
      "***both***\n"
      "\n"
      "~~marks~~\n"
      "\n"
      "[link\\_here](https://example.com/)\n"
      "\n"
      "* starred\n"
      "- a) lettered\n"
      "- bulleted\n"
      "    - deeper\n"
      "\n"
      "1. first\n"
      "2. second";
  require(markdown == expected,
          "markdown escaping/marker/formatting rules differ:\n" + markdown);
}

// Custom meta fields render in the order the exports give them: a name
// already carrying a namespace first, then the pipestream-namespaced folds of
// the rest, with a collision between two folded names broken by a numeric
// suffix. The wire map is unordered, so this order is the export's own
// deterministic choice, shared with the canonical JSON export. A string
// inside a container is quoted and its non-printable code points spelled
// out; a string standing alone is not.
void verify_markdown_custom_meta_field_order() {
  docv1::Document document = base_document("meta-order.pdf");
  auto& fields = *document.mutable_body()->mutable_meta()->mutable_custom_fields();
  fields["A"].set_string_value("capital");
  fields["acme__note"].set_string_value("conforming");
  fields["z:one"].set_string_value("folded");
  fields["z_one"].set_string_value("collides");
  auto* list = fields["acme__list"].mutable_list_value();
  list->add_values()->set_string_value("a\xc2\xa0" "b");      // U+00A0
  list->add_values()->set_string_value("z\xe2\x80\x8b" "w");  // U+200B
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "body");

  const std::string markdown = grparse::render_markdown(document);
  require(markdown == "body\n\n['a\\xa0b', 'z\\u200bw']\n\nconforming\n\ncapital"
                      "\n\nfolded\n\ncollides",
          "custom meta field order differs:\n" + markdown);
}

void verify_markdown_image_export_modes() {
  docv1::Document document = base_document("images.pdf");
  add_picture(&document, "#/body", "data:image/png;base64,abc");

  require_contains(grparse::render_markdown(document), "<!-- image -->",
                   "default export mode keeps the placeholder");

  grparse::MarkdownOptions embedded;
  embedded.image_export_mode = grparse::MarkdownOptions::ImageExportMode::kEmbedded;
  require_contains(grparse::render_markdown(document, embedded),
                   "![](data:image/png;base64,abc)",
                   "embedded mode emits the ImageRef uri");

  grparse::MarkdownOptions referenced;
  referenced.image_export_mode = grparse::MarkdownOptions::ImageExportMode::kReferenced;
  require_contains(grparse::render_markdown(document, referenced),
                   "![](data:image/png;base64,abc)",
                   "referenced mode emits the ImageRef uri when no sidecar path exists");

  docv1::Document bare = base_document("bare.pdf");
  add_picture(&bare, "#/body", "");
  require_contains(grparse::render_markdown(bare, embedded), "<!-- image -->",
                   "embedded mode falls back to the placeholder without a uri");
}

// The reference's page_break_placeholder: a part between an item on one page
// and the next item on a later page, placed before a list whose first item
// opens the new page, and never inside the first page or between items of
// one page.
void verify_markdown_page_break_placeholder() {
  docv1::Document document = base_document("pages.pdf");
  add_text(&document, "#/body", docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT, "one");
  add_prov_to_last_text(&document, 1, 0, 0, 10, 10);
  add_text(&document, "#/body", docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT, "still one");
  add_prov_to_last_text(&document, 1, 0, 20, 10, 30);
  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "two");
  add_prov_to_last_text(&document, 2, 0, 0, 10, 10);
  add_text(&document, "#/body", docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT, "three");
  add_prov_to_last_text(&document, 3, 0, 0, 10, 10);

  grparse::MarkdownOptions options;
  options.page_break_placeholder = "<!-- page break -->";
  const std::string markdown = grparse::render_markdown(document, options);
  require(markdown == "one\n\nstill one\n\n<!-- page break -->\n\n- two\n\n<!-- page break -->\n\nthree",
          "page break placement differs:\n" + markdown);
  require(grparse::render_markdown(document) == "one\n\nstill one\n\n- two\n\nthree",
          "no placeholder, no page breaks");
}

}  // namespace document_render_test

