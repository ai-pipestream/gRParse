// Tables, figures, captions and barcodes, and the ledgers detected twice.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "grparse/docling_map.h"
#include "grparse/document_assembly.h"
#include "grparse/document_repair.h"
#include "grparse/ocr_types.h"
#include "grparse/region_geometry.h"
#include "../../src/chunking/chunker.h"
#include "support/check.h"

namespace document_assembly_test {

// Model-structured cells override the geometry grid: spans and header flags
// come from the model, text binds by cell box, the row grid repeats spanning
// cells across covered positions and blank-fills unclaimed ones.
void verify_structured_cells_override_geometry() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000, {line("Region", 300), line("North", 360)}};
  grparse::LayoutRegion table{"table", 0.8F, 0, 250, 1000, 450};
  table.structured_cells = {
      {0, 0, 1, 2, true, 0, 290, 500, 340},
      {1, 0, 1, 1, false, 0, 350, 200, 400},
  };
  page.regions = {table};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  const auto& table_data = data.tables(0).data();
  require(table_data.num_rows() == 2 && table_data.num_cols() == 2,
          "grid extents come from spans, not cell count");
  require(table_data.table_cells_size() == 2, "flat list holds each cell once");
  const auto& header = table_data.table_cells(0);
  require(header.text() == "Region" && header.col_span() == 2 && header.column_header() &&
              header.start_col_offset_idx() == 0 && header.end_col_offset_idx() == 2,
          "header cell keeps its span and thead flag");
  require(header.bbox().l() == 10 && header.bbox().t() == 300 && header.bbox().r() == 90 &&
              header.bbox().b() == 310,
          "a structured cell with text takes its words' box, not the model box");
  require(table_data.table_cells(1).text() == "North" && !table_data.table_cells(1).column_header(),
          "body cell binds its line and stays unflagged");
  require(table_data.grid_size() == 2 && table_data.grid(0).cells_size() == 2,
          "grid stays rectangular");
  require(table_data.grid(0).cells(0).text() == "Region" &&
              table_data.grid(0).cells(1).text() == "Region",
          "spanning cells repeat across covered grid positions");
  require(table_data.grid(1).cells(1).text().empty() &&
              table_data.grid(1).cells(1).start_col_offset_idx() == 1,
          "unclaimed positions blank-fill with their own offsets");
}

// A table whose structure decode was cut off carries the cut on its region.
// Assembly says so with a typed warning on the page and on that table's own
// ref, and a table extended from line geometry names both producers. A
// table whose decode reached its end raises nothing.
void verify_a_cut_off_structure_decode_is_a_typed_warning_on_its_table() {
  namespace docv1 = ai::pipestream::document::v1;
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000,
                        {line("Whole", 110), line("Head", 300), line("North", 360),
                         line("South", 420), line("Alone", 610)}};
  grparse::LayoutRegion whole{"table", 0.8F, 0, 100, 1000, 150};
  whole.structured_cells = {{0, 0, 1, 1, false, 0, 100, 500, 150}};
  // The model placed two cells; the third was built from the line under them.
  grparse::LayoutRegion extended{"table", 0.8F, 0, 250, 1000, 450};
  extended.structured_cells = {{0, 0, 1, 1, true, 0, 290, 500, 340},
                               {1, 0, 1, 1, false, 0, 350, 500, 400},
                               {2, 0, 1, 1, false, 0, 410, 500, 440}};
  extended.structure_cut = 2;
  // Cut off as well, with no text under the model's last cell to add.
  grparse::LayoutRegion bare{"table", 0.8F, 0, 600, 1000, 650};
  bare.structured_cells = {{0, 0, 1, 1, false, 0, 600, 500, 650}};
  bare.structure_cut = 1;
  page.regions = {whole, extended, bare};

  std::vector<grparse::Warning> warnings;
  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 7, &cursor, &data, &warnings);
  require(data.tables_size() == 3, "three tables on the page");
  require(warnings.size() == 2, "one warning per cut-off table, none for the whole one: " +
                                    std::to_string(warnings.size()));
  for (const grparse::Warning& warning : warnings) {
    require(warning.code == docv1::WARNING_CODE_TABLE_STRUCTURE_TRUNCATED && warning.page_no == 7,
            "the cut-off is typed and on its page: " + warning.message);
  }
  require(warnings[0].item_ref == "#/tables/1" && warnings[1].item_ref == "#/tables/2",
          "each warning names its own table: " + warnings[0].item_ref + ", " +
              warnings[1].item_ref);
  require(warnings[0].message.contains("placed by line geometry") &&
              warnings[1].message.contains("no row was added"),
          "the words say whether rows were added: " + warnings[0].message + " | " +
              warnings[1].message);
  require(data.tables(0).source_size() == 1 && data.tables(2).source_size() == 1 &&
              data.tables(2).source(0).collector().model() == "slanet-plus",
          "a table with no cell from line geometry keeps the model as its one source");
  require(data.tables(1).source_size() == 2 &&
              data.tables(1).source(0).collector().model() == "slanet-plus" &&
              data.tables(1).source(1).collector().model() == "geometry",
          "the extended table names the model and line geometry");
}

// A figure region carrying captured PNG bytes becomes an ImageRef data URI
// whose pixel size is read from the PNG header itself.
void verify_captured_figure_bytes_become_image_refs() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000, {line("body", 100)}};
  // Minimal PNG prefix: 8-byte signature, IHDR length/tag, width 300, height 200.
  page.regions = {{"picture", 0.7F, 0, 500, 1000, 800,
                   {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0x0D, 'I', 'H', 'D',
                    'R', 0, 0, 0x01, 0x2C, 0, 0, 0, 0xC8}}};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.pictures_size() == 1 && data.pictures(0).has_image(),
          "captured bytes must attach an ImageRef");
  const auto& image = data.pictures(0).image();
  require(image.mimetype() == "image/png", "image mimetype");
  require(image.size().width() == 300 && image.size().height() == 200,
          "image size comes from the PNG header");
  require(image.data() == std::string(page.regions[0].image_png.begin(),
                                      page.regions[0].image_png.end()),
          "the crop's PNG bytes are held in ImageRef.data");
  require(image.uri().empty(), "bytes the document holds get no URI, got '" + image.uri() + "'");
  require(data.pictures(0).annotations_size() == 0, "no classes means no annotations");

  grparse::AssemblyCursor classified_cursor;
  grparse::OcrPage classified{1000, 1000, {line("caption", 100)}};
  grparse::LayoutRegion figure{"picture", 0.7F, 0, 500, 1000, 800};
  figure.figure_classes = {{"bar_chart", 0.9F}, {"other", 0.1F}};
  classified.regions = {figure};
  ai::pipestream::parse::v1::PageData classified_data;
  grparse::append_page_data(classified, 1, &classified_cursor, &classified_data);
  require(classified_data.pictures(0).annotations(0).has_classification(),
          "classification uses the oneof arm");
  const auto& annotation = classified_data.pictures(0).annotations(0).classification();
  require(annotation.kind().empty() &&
              annotation.provenance() == "figure-classifier",
          "classification annotation carries its provenance without deprecated field 1");
  require(annotation.predicted_classes_size() == 2 &&
              annotation.predicted_classes(0).class_name() == "bar_chart" &&
              annotation.predicted_classes(0).confidence() > 0.89,
          "predicted classes keep their order and confidence");
}

// A captured page preview becomes the page's own ImageRef; its pixel size
// comes from the PNG header while the page size keeps its coordinate space.
void verify_page_preview_becomes_page_image() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{612, 792, {line("body", 100)}};
  // Minimal PNG prefix: 8-byte signature, IHDR length/tag, width 300, height 200.
  page.preview_png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0x0D,
                      'I',  'H', 'D', 'R', 0,    0,    0x01, 0x2C, 0, 0, 0, 0xC8};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.page_meta().has_image(), "the preview must attach to the page");
  const auto& image = data.page_meta().image();
  require(image.mimetype() == "image/png", "preview mimetype");
  require(image.size().width() == 300 && image.size().height() == 200,
          "preview pixel size comes from the PNG header");
  require(image.data() == std::string(page.preview_png.begin(), page.preview_png.end()),
          "the preview's PNG bytes are held in ImageRef.data");
  require(image.uri().empty(), "bytes the document holds get no URI, got '" + image.uri() + "'");
  require(data.page_meta().size().width() == 612 && data.page_meta().size().height() == 792,
          "the page size keeps the page's own coordinate space");

  grparse::AssemblyCursor bare_cursor;
  grparse::OcrPage bare{612, 792, {line("body", 100)}};
  ai::pipestream::parse::v1::PageData bare_data;
  grparse::append_page_data(bare, 1, &bare_cursor, &bare_data);
  require(!bare_data.page_meta().has_image(), "no preview, no page image");
}

// A decoded QR code on an unclassified figure yields exactly one
// annotation, and it is the typed barcode arm.
void verify_a_decoded_qr_is_exactly_one_typed_annotation() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000, {line("caption", 100)}};
  grparse::LayoutRegion figure{"picture", 0.7F, 0, 500, 1000, 800};
  figure.barcodes = {{"QRCode", "https://example.com/qr"}};
  page.regions = {figure};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.pictures_size() == 1, "figure region must emit a picture");
  const auto& picture = data.pictures(0);
  require(picture.annotations_size() == 1, "one payload, one annotation");
  require(picture.annotations(0).has_barcode() &&
              picture.annotations(0).barcode().value() == "https://example.com/qr" &&
              picture.annotations(0).barcode().format() == "QRCode",
          "the one annotation is the typed barcode arm");
}

// Decoded barcode payloads become typed barcode annotations, one per
// payload, alongside any classification; no misc-annotation Struct copy.
void verify_barcode_payloads_become_typed_annotations() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000, {line("caption", 100)}};
  grparse::LayoutRegion figure{"picture", 0.7F, 0, 500, 1000, 800};
  figure.figure_classes = {{"qr_code", 0.95F}};
  figure.barcodes = {{"QRCode", "https://example.com/a"}, {"Code128", "SKU-1234"}};
  page.regions = {figure};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.pictures_size() == 1, "figure region must emit a picture");
  const auto& picture = data.pictures(0);
  require(picture.annotations_size() == 3,
          "classification plus exactly one typed arm per payload");
  require(picture.annotations(0).has_classification(), "classification annotation stays first");
  const auto& typed = picture.annotations(1).barcode();
  require(picture.annotations(1).has_barcode() && typed.format() == "QRCode" &&
              typed.value() == "https://example.com/a" && typed.provenance() == "zxing-cpp",
          "the typed arm carries format, value, and provenance");
  require(picture.annotations(2).has_barcode() &&
              picture.annotations(2).barcode().value() == "SKU-1234",
          "every payload gets its own typed arm");
  for (const auto& annotation : picture.annotations()) {
    require(!annotation.has_misc(), "no legacy misc-annotation Struct is written");
  }
  require(!picture.has_meta() ||
              picture.meta().custom_fields().count("pipestream__barcodes") == 0,
          "the wire carries barcodes typed only; exporters derive the "
          "dialect projection themselves");
  const auto& classified_meta = picture.meta().classification();
  require(classified_meta.predictions_size() == 1 &&
              classified_meta.predictions(0).class_name() == "qr_code" &&
              classified_meta.predictions(0).created_by() == "figure-classifier",
          "classification lands in meta as well as the wire annotation");
}

// A line whose center misses every recognized cell of a structured table is
// not carried by the table item and must stay ordinary body text.
void verify_unclaimed_table_line_stays_body_text() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 1000, {line("inside", 300), line("stray", 380)}};
  grparse::LayoutRegion table{"table", 0.8F, 0, 250, 1000, 450};
  // One recognized cell covering only the first line's center.
  table.structured_cells = {{0, 0, 1, 1, false, 0, 290, 1000, 340}};
  page.regions = {table};

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.texts_size() == 1 && data.texts(0).text().base().text() == "stray",
          "the unclaimed line survives as body text");
  require(data.tables(0).data().table_cells(0).text() == "inside",
          "the claimed line lives in its cell");
}

// A caption binds to the nearest float it visually labels and leaves the
// body graph; a caption with no float in reach stays free prose.
void verify_captions_attach_to_nearest_float() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{1000, 2000,
                        {line("Figure 1: shoreline", 820), line("Orphan caption", 1900)}};
  page.regions = {
      {"picture", 0.7F, 0, 500, 1000, 800},
      {"caption", 0.9F, 0, 810, 1000, 840},
      {"caption", 0.9F, 0, 1890, 1000, 1930},
  };

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.pictures_size() == 1 && data.texts_size() == 2, "one picture, two captions");
  const auto& attached = data.texts(0).text().base();
  require(attached.label() == ai::pipestream::document::v1::DOC_ITEM_LABEL_CAPTION,
          "caption label survives attachment");
  require(attached.parent().ref() == "#/pictures/0", "the near caption re-parents to its float");
  require(data.pictures(0).captions_size() == 1 &&
              data.pictures(0).captions(0).ref() == attached.self_ref(),
          "the float claims the caption by reference");
  require(data.pictures(0).children_size() == 1 &&
              data.pictures(0).children(0).ref() == attached.self_ref(),
          "the float lists the caption it parents among its children");
  const auto& orphan = data.texts(1).text().base();
  require(orphan.parent().ref() == "#/body", "a caption with no float in reach stays body prose");

  grparse::AssemblyCursor document_cursor;
  ai::pipestream::document::v1::Document document;
  std::string plain_text;
  grparse::append_page_to_document(page, 1, &document_cursor, &document, &plain_text);
  bool claimed_in_body = false;
  for (const auto& child : document.body().children()) {
    if (child.ref() == attached.self_ref()) claimed_in_body = true;
  }
  require(!claimed_in_body, "a claimed caption never doubles as a body child");
  require(plain_text == "Figure 1: shoreline\nOrphan caption",
          "captions keep their place in the text stream");
  require(grparse::docling_integrity_errors(document).empty(),
          "a claimed picture caption leaves the document well linked");
}

// A parent link is written on both sides: every caption a table or a
// picture claims names the float as its parent AND sits in the float's
// children list. A caption whose parent does not list it is the one-sided
// link the integrity check reports ("parent #/tables/0 does not list
// #/texts/1 as a child"), and the opt-in repair_referenced_orphans pass must
// find nothing to mend in a document this assembler produced.
void verify_claimed_captions_are_listed_by_their_float() {
  grparse::OcrPage page{1000, 2000,
                        {line("Table 1: yields", 280), line("Region", 320),
                         line("Figure 2: the site", 1420), line("Closing prose", 1700)}};
  page.regions = {
      {"caption", 0.9F, 0, 270, 1000, 300},
      {"table", 0.9F, 0, 310, 1000, 600},
      {"picture", 0.8F, 0, 900, 1000, 1400},
      {"caption", 0.9F, 0, 1410, 1000, 1440},
  };

  grparse::AssemblyCursor cursor;
  ai::pipestream::document::v1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  std::string plain_text;
  grparse::append_page_to_document(page, 1, &cursor, &document, &plain_text);
  require(document.tables_size() == 1 && document.pictures_size() == 1,
          "one table and one picture");

  const auto lists = [](const auto& refs, const std::string& ref) {
    for (const auto& entry : refs) {
      if (entry.ref() == ref) return true;
    }
    return false;
  };
  const auto& table = document.tables(0);
  const auto& picture = document.pictures(0);
  require(table.captions_size() == 1 && picture.captions_size() == 1,
          "each float claims the caption beside it");
  const std::string table_caption = table.captions(0).ref();
  const std::string picture_caption = picture.captions(0).ref();
  require(table_caption != picture_caption, "the two captions bind to different floats");
  for (const auto& text : document.texts()) {
    const auto& base = text.text().base();
    if (base.self_ref() == table_caption) {
      require(base.parent().ref() == table.self_ref(), "the table caption names the table");
    } else if (base.self_ref() == picture_caption) {
      require(base.parent().ref() == picture.self_ref(), "the picture caption names the picture");
    } else {
      require(base.parent().ref() == "#/body", "other prose stays on the body");
    }
  }
  require(lists(table.children(), table_caption),
          "the table lists its caption among its children");
  require(lists(picture.children(), picture_caption),
          "the picture lists its caption among its children");
  require(!lists(document.body().children(), table_caption) &&
              !lists(document.body().children(), picture_caption),
          "a claimed caption is not also a body child");

  const auto errors = grparse::docling_integrity_errors(document);
  std::string joined;
  for (const auto& error : errors) joined += error + "; ";
  require(errors.empty(), "the assembled page is well linked: " + joined);
  ai::pipestream::document::v1::Document repaired = document;
  require(grparse::repair_referenced_orphans(&repaired) == 0,
          "the orphan repair finds no one-sided caption link to mend");
}

// The table the parse derives from a finished document is the one the CV
// path records while it assembles pages: same items, same spans, furniture
// included, across page boundaries. The CV rows only add how each item was
// read.
void verify_derived_offsets_match_the_assembled_rows() {
  grparse::OcrPage first{1000, 1000,
                         {line("running header", 10), line("café body", 500),
                          line("page 1", 950)}};
  first.regions = {
      {"page_header", 0.9F, 0, 0, 1000, 40},
      {"text", 0.9F, 0, 480, 1000, 540},
      {"page_footer", 0.9F, 0, 930, 1000, 1000},
  };
  grparse::OcrPage second{1000, 1000, {line("second page", 100), line("ends here", 300)}};

  ai::pipestream::document::v1::Document document;
  grparse::AssemblyCursor cursor;
  std::string plain_text;
  google::protobuf::RepeatedPtrField<ai::pipestream::parse::v1::TextOffset> rows;
  grparse::append_page_to_document(first, 1, &cursor, &document, &plain_text, &rows);
  grparse::append_page_to_document(second, 2, &cursor, &document, &plain_text, &rows);
  require(rows.size() == document.texts_size() && rows.size() == 5,
          "the CV path records one row per text item");

  auto derived = grparse::chunking::derive_offsets(document);
  require(static_cast<int>(derived.size()) == rows.size(), "one derived row per text item");
  for (const auto& row : rows) {
    const auto entry = derived.find(row.self_ref());
    require(entry != derived.end() && entry->second.start == row.utf_start() &&
                entry->second.end == row.utf_end(),
            "the derived span equals the assembled span for " + row.self_ref());
  }
  grparse::chunking::overlay_sources(rows, &derived);
  for (const auto& row : rows) {
    require(derived.at(row.self_ref()).source == row.source(),
            "every assembled row lends its source to the derived table");
  }
}

namespace {

// The scanned general-ledger pages of a court filing, assembled the way
// the scheduler hands them over: detections settled by
// resolve_region_overlaps first. Each page reads top to bottom, its table
// first and the lines no cell claims after it in the order they sit.
grparse::OcrLine boxed_line(std::string text, int left, int top, int right, int bottom) {
  return grparse::OcrLine{std::move(text),
                          {{left, top}, {right, top}, {right, bottom}, {left, bottom}},
                          0.9F};
}

std::vector<std::string> body_refs(const ai::pipestream::parse::v1::PageData& data) {
  std::vector<std::string> order;
  for (const auto& ref : data.body_order()) order.push_back(ref.ref());
  return order;
}

}  // namespace

void verify_ledger_amount_in_a_nested_box_lands_in_its_cell() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{2200, 1701,
                        {boxed_line("Date", 1290, 210, 1360, 240),
                         boxed_line("Total for", 1290, 1330, 1400, 1360),
                         boxed_line("-8,020.00", 1812, 1319, 1900, 1346),
                         boxed_line(".00", 1733, 1494, 1775, 1530)}};
  grparse::LayoutRegion table{"table", 0.510F, 93, 200, 1924, 1527};
  table.structured_cells = {{0, 0, 1, 1, true, 1280, 200, 1400, 250},
                            {1, 0, 1, 1, false, 1280, 1311, 1400, 1365},
                            {1, 1, 1, 1, false, 1788, 1311, 1918, 1355}};
  page.regions = {{"text", 0.551F, 1817, 1322, 1896, 1342}, table};
  grparse::resolve_region_overlaps(page.regions, page.lines, page.width, page.height);

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.texts_size() == 1 && data.texts(0).text().base().text() == ".00",
          "only the line no cell claims stays body text");
  require(data.tables(0).data().table_cells(2).text() == "-8,020.00",
          "the amount lives in its End Bal cell");
  require(body_refs(data) == std::vector<std::string>{"#/tables/0", "#/texts/0"},
          "the table reads before its stray line");
}

// p862: the table detected twice, one box inside the other, and text boxes
// around a GL number inside it. One table remains, and its unclaimed lines
// follow it top to bottom.
void verify_ledger_detected_twice_reads_as_one_table() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{2200, 1701,
                        {boxed_line("End Bal", 1792, 223, 1875, 254),
                         boxed_line("Lender Credits", 400, 310, 700, 340),
                         boxed_line("42400-1521 80", 124, 1276, 253, 1305),
                         boxed_line("10/06/14", 1281, 1513, 1362, 1541)}};
  grparse::LayoutRegion inner{"table", 0.564F, 313, 215, 1880, 1130};
  inner.structured_cells = {{0, 0, 1, 1, false, 380, 300, 720, 350}};
  grparse::LayoutRegion outer{"table", 0.554F, 76, 221, 1909, 1543};
  outer.structured_cells = {{0, 0, 1, 1, false, 380, 300, 720, 350}};
  page.regions = {{"text", 0.574F, 130, 1282, 249, 1300}, inner, outer,
                  {"page_header", 0.521F, 2024, 467, 2055, 1285}};
  grparse::resolve_region_overlaps(page.regions, page.lines, page.width, page.height);

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.tables_size() == 1 && data.tables(0).prov(0).bbox().l() == 76,
          "one table remains, the larger box");
  require(data.tables(0).data().table_cells(0).text() == "Lender Credits",
          "the kept table carries the shared cell");
  std::vector<std::string> texts;
  for (const auto& item : data.texts()) texts.push_back(item.text().base().text());
  require(texts == std::vector<std::string>{"End Bal", "42400-1521 80", "10/06/14"},
          "the unclaimed lines read top to bottom");
  require(body_refs(data) ==
              std::vector<std::string>{"#/tables/0", "#/texts/0", "#/texts/1", "#/texts/2"},
          "the table heads its lines");
}

// p848: the detector boxed the whole scanned ledger as one picture. The
// picture is the page; its title and text read as the page's prose.
void verify_page_sized_picture_over_a_ledger_is_dropped() {
  grparse::AssemblyCursor cursor;
  grparse::OcrPage page{2200, 1701,
                        {boxed_line("General Ledger by Branch", 801, 209, 1322, 260),
                         boxed_line("Company: Ameripro Funding, Inc.", 812, 253, 1315, 297),
                         boxed_line("41100-152180", 120, 520, 260, 545),
                         boxed_line("Origination Fees", 320, 520, 500, 545)}};
  page.regions = {{"section_header", 0.602F, 805, 208, 1317, 250},
                  {"picture", 0.573F, 0, 3, 2200, 1701},
                  {"text", 0.507F, 94, 260, 1896, 1499}};
  grparse::resolve_region_overlaps(page.regions, page.lines, page.width, page.height);

  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(page, 1, &cursor, &data);
  require(data.pictures_size() == 0, "the page-sized picture is gone");
  require(body_refs(data) == std::vector<std::string>{"#/texts/0", "#/texts/1"},
          "the title reads before the ledger text");
  require(data.texts(0).has_section_header() &&
              data.texts(1).text().base().text().starts_with("Company:"),
          "the title and the ledger text keep their regions");
}

}  // namespace document_assembly_test

