// Where a chart goes: on its sheet, its slide or its page, and which cells it shows.

#include "cases.h"
#include "common.h"

#include <stdexcept>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

officev1::StreamPagesResponse sheet_chart_event(int sheet_index, const std::string& name,
                                                int end_row, int end_column) {
  officev1::StreamPagesResponse event;
  officev1::SheetChart* chart = event.mutable_sheet_chart();
  chart->set_sheet_index(sheet_index);
  chart->set_name(name);
  officev1::SheetRangeRef* range = chart->add_ranges();
  range->set_start_row(0);
  range->set_start_column(0);
  range->set_end_row(end_row);
  range->set_end_column(end_column);
  chart->set_has_column_headers(true);
  chart->set_has_row_headers(true);
  return event;
}

// The sheet behind the chart: a header row and three data rows.
void feed_sales_sheet(grparse::DoclingMapper* mapper) {
  mapper->consume(sheet_event(0, "Sales", 3, 2));
  officev1::StreamPagesResponse header = row_event(0, 0);
  text_cell(header.mutable_sheet_row(), 0, "Region");
  text_cell(header.mutable_sheet_row(), 1, "Q1");
  text_cell(header.mutable_sheet_row(), 2, "Q2");
  mapper->consume(header);
  const char* regions[] = {"North", "South", "West"};
  const double q1[] = {120.0, 80.0, 64.0};
  const double q2[] = {135.5, 97.0, 70.25};
  for (int i = 0; i < 3; i++) {
    officev1::StreamPagesResponse row = row_event(0, i + 1);
    text_cell(row.mutable_sheet_row(), 0, regions[i]);
    number_cell(row.mutable_sheet_row(), 1, q1[i]);
    number_cell(row.mutable_sheet_row(), 2, q2[i]);
    mapper->consume(row);
  }
}

std::string caption_text(const docv1::Document& document, const docv1::PictureItem& picture) {
  require(picture.captions_size() == 1, "the chart carries one caption");
  const std::string& ref = picture.captions(0).ref();
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.has_text() && item.text().base().self_ref() == ref) {
      require(item.text().base().label() == docv1::DOC_ITEM_LABEL_CAPTION,
              "the caption is a CAPTION item");
      require(item.text().base().parent().ref() == picture.self_ref(),
              "the caption parents under the chart");
      return item.text().base().text();
    }
  }
  throw std::runtime_error("caption " + ref + " is not a text item");
}

}  // namespace

void verify_sheet_chart_pairs_with_its_embedded_object() {
  grparse::DoclingMapper mapper;
  mapper.consume(spreadsheet_info_event());
  // The draw-page object arrives before the sheet, as the collector emits it.
  mapper.consume(chart_object_event(0, "Chart 1", 4779, 299));
  const docv1::Document& streaming = mapper.document();
  require(streaming.pictures_size() == 0,
          "a sheet chart waits for the sheet that places it");
  feed_sales_sheet(&mapper);
  mapper.consume(sheet_chart_event(0, "Object 1", 3, 2));
  mapper.consume(status_event());

  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1, "one chart, one picture: no empty twin");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.label() == docv1::DOC_ITEM_LABEL_CHART, "the picture is a CHART item");
  require(picture.parent().ref() == document.groups(0).self_ref(),
          "the chart sits under its sheet group");
  require(picture.has_image() && picture.image().mimetype() == "image/png",
          "the replacement graphic rides on the chart");
  require(picture.image().data() == "\x89PNG-bytes" && picture.image().uri().empty(),
          "the replacement graphic is held as the bytes the service sent, not as a data URI");
  require(picture.has_chart() && picture.chart().sources_size() == 1 &&
              picture.chart().sources(0).end().row() == 3 &&
              picture.chart().sources(0).start().sheet() == "Sales" &&
              picture.chart().has_column_headers(),
          "the sheet ranges are the chart's typed provenance");
  require(picture.prov_size() == 1 && picture.prov(0).page_no() == 1 &&
              picture.prov(0).bbox().l() == 4779 && picture.prov(0).bbox().r() == 12779,
          "the chart keeps the object's laid-out box");
  require(picture.shape().name() == "Chart 1", "the object's name is the shape name");
  require(caption_text(document, picture) == "Revenue by region",
          "the chart title is the caption");

  // The bound table: a child of the chart, the series as columns.
  require(document.tables_size() == 2, "the sheet table and the chart's own table");
  const docv1::TableItem& table = document.tables(1);
  require(table.parent().ref() == picture.self_ref(), "the data table parents under the chart");
  bool listed = false;
  for (const docv1::RefItem& child : picture.children()) {
    if (child.ref() == table.self_ref()) listed = true;
  }
  require(listed, "the chart lists its data table among its children");
  const docv1::TableData& data = table.data();
  require(data.num_rows() == 4 && data.num_cols() == 3, "categories down, series across");
  const docv1::TableCell* corner = cell_at(data, 0, 0);
  const docv1::TableCell* q2 = cell_at(data, 0, 2);
  const docv1::TableCell* south = cell_at(data, 2, 0);
  const docv1::TableCell* value = cell_at(data, 3, 2);
  require(corner != nullptr && corner->text() == "Region" && corner->column_header(),
          "the axis title heads the category column");
  require(q2 != nullptr && q2->text() == "Q2" && q2->column_header(),
          "series labels are column headers");
  require(south != nullptr && south->text() == "South" && south->row_header(),
          "categories are row headers");
  require(value != nullptr && value->text() == "70.25" && value->value().number() == 70.25,
          "values stay numeric beside their display text");
  require(data.columns_size() == 3 && data.columns(0).name() == "Region" &&
              data.columns(2).name() == "Q2" && data.columns(2).declared_type() == "number",
          "the column schema names the axis and the series");
  require(data.grid_size() == 4 && data.grid(0).cells(1).column_header(),
          "the grid mirrors the header flags");
  require(data.row_prov_size() == 4 && data.row_prov(0).grid().row() == 0 &&
              data.row_prov(3).grid().row() == 3 && data.row_prov(3).grid().sheet() == "Sales",
          "each table row points back at its sheet row");
  require(table.prov_size() == 1 && table.prov(0).bbox().l() == 4779,
          "the table shares the chart's box");
  require(table.source_size() == 1 && table.source(0).collector().collector() == "libreoffice",
          "the table is attributed like every mapped item");

  bool bar = false;
  bool tabular = false;
  for (const docv1::PictureAnnotation& annotation : picture.annotations()) {
    if (annotation.has_bar_chart()) bar = annotation.bar_chart().y_axis_label() == "kUSD";
    if (annotation.has_tabular_chart()) tabular = true;
  }
  require(bar && tabular, "the typed annotations stay on the chart");
  require(document.attachments_size() == 1 && document.attachments(0).item_ref() == picture.self_ref(),
          "the embedded object is registered once, against the chart");
  require(grparse::docling_integrity_errors(document).empty(),
          "the chart composite stays well formed");
}

void verify_sheet_chart_without_object_folds_the_sheet_cells() {
  grparse::DoclingMapper mapper;
  mapper.consume(spreadsheet_info_event());
  feed_sales_sheet(&mapper);
  mapper.consume(sheet_chart_event(0, "Object 1", 3, 2));
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1 && document.tables_size() == 2,
          "a sheet chart with no object still binds a table");
  const docv1::TableData& data = document.tables(1).data();
  require(data.num_rows() == 4 && data.num_cols() == 3, "the table is the source range");
  const docv1::TableCell* header = cell_at(data, 0, 1);
  const docv1::TableCell* label = cell_at(data, 2, 0);
  const docv1::TableCell* value = cell_at(data, 1, 2);
  require(header != nullptr && header->text() == "Q1" && header->column_header(),
          "has_column_headers marks the first range row");
  require(label != nullptr && label->text() == "South" && label->row_header(),
          "has_row_headers marks the first range column");
  require(value != nullptr && value->value().number() == 135.5,
          "sheet values keep their typed value in the chart table");
  require(!document.pictures(0).has_image(), "no object, no image to carry");
  require(document.pictures(0).captions_size() == 0, "no title known, no caption minted");
  require(document.pictures(0).prov_size() == 1 &&
              !document.pictures(0).prov(0).has_bbox() &&
              document.pictures(0).prov(0).page_no() == 1,
          "a chart no object placed stamps no fabricated zero-area box");
  require(document.tables(1).prov_size() == 1 &&
              !document.tables(1).prov(0).has_bbox(),
          "its bound table stamps no fabricated box either");
  require(mapper.warnings().size() == 3 &&
              mapper.warnings()[0].contains("has no geometry") &&
              mapper.warnings()[1].contains("no laid-out geometry") &&
              mapper.warnings()[2].contains("header row inferred"),
          "the sheet's missing geometry, the guessed header row and the "
          "chart's missing geometry are each named: "
          + (mapper.warnings().size() == 3
                 ? mapper.warnings()[0] + " | " + mapper.warnings()[1] + " | "
                       + mapper.warnings()[2]
                 : std::to_string(mapper.warnings().size()) + " warnings"));
  require(grparse::docling_integrity_errors(document).empty(), "the fallback stays well formed");
}

void verify_unplaced_chart_flushes_under_its_sheet_at_the_end() {
  grparse::DoclingMapper mapper;
  mapper.consume(spreadsheet_info_event());
  mapper.consume(chart_object_event(0, "Chart 1", 100, 200));
  mapper.consume(sheet_event(0, "Empty", 0, 0));
  require(mapper.document().pictures_size() == 0, "still waiting after the sheet header");
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1 &&
              document.pictures(0).parent().ref() == document.groups(0).self_ref(),
          "the stream end places a chart no SheetChart claimed under its sheet");
  require(document.tables_size() == 2 && cell_at(document.tables(1).data(), 1, 1) != nullptr,
          "the flushed chart binds its series table");
  require(grparse::docling_integrity_errors(document).empty(), "the flush stays well formed");
}

void verify_slide_ole_shape_places_the_chart() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse info_event;
  officev1::DocumentInfo* info = info_event.mutable_document_info();
  info->set_document_id("deck.pptx");
  info->set_source_format("pptx");
  info->set_page_count(1);
  info->set_document_type("presentation");
  info->add_page_rects()->set_width_twips(14400);
  mapper.consume(info_event);
  mapper.consume(chart_object_event(0, "Chart 2", 1440, 2160));

  officev1::StreamPagesResponse slide_event;
  slide_event.mutable_slide()->set_index(0);
  slide_event.mutable_slide()->set_name("Trend");
  mapper.consume(slide_event);

  officev1::StreamPagesResponse title_event;
  officev1::SlideShape* title = title_event.mutable_slide_shape();
  title->set_slide_index(0);
  title->set_shape_type("com.sun.star.presentation.TitleTextShape");
  title->set_placeholder_role(officev1::PLACEHOLDER_ROLE_TITLE);
  *title->add_paragraphs()->add_runs() = make_run("Trend");
  mapper.consume(title_event);

  // The chart's own shape: an OLE2 shape with one empty run, as the office
  // core reports object shapes.
  officev1::StreamPagesResponse ole_event;
  officev1::SlideShape* ole = ole_event.mutable_slide_shape();
  ole->set_slide_index(0);
  ole->set_z_order(1);
  ole->set_shape_type("com.sun.star.drawing.OLE2Shape");
  ole->mutable_position()->set_x(1440);
  ole->mutable_position()->set_y(2160);
  ole->set_width_twips(8000);
  ole->set_height_twips(4000);
  ole->add_paragraphs()->add_runs()->set_char_offset(-1);
  mapper.consume(ole_event);
  mapper.consume(status_event());

  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1, "the OLE2 shape and the object are one chart");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.label() == docv1::DOC_ITEM_LABEL_CHART &&
              picture.parent().ref() == document.groups(0).self_ref(),
          "the chart sits under its slide, where the shape walk placed it");
  const docv1::GroupItem& slide = document.groups(0);
  require(slide.children_size() == 2 && slide.children(1).ref() == picture.self_ref(),
          "the chart follows the title in slide order");
  int empty_texts = 0;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.has_text() && item.text().base().text().empty()) empty_texts++;
  }
  require(empty_texts == 0, "the object shape's empty run makes no text item");
  require(caption_text(document, picture) == "Revenue by region", "the slide chart is captioned");
  require(document.tables_size() == 1 &&
              document.tables(0).parent().ref() == picture.self_ref(),
          "the slide chart binds its table");
  require(grparse::docling_integrity_errors(document).empty(), "the slide chart stays well formed");
}

void verify_writer_chart_binds_on_arrival() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  officev1::StreamPagesResponse event = chart_object_event(0, "Object 3", 0, 0);
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->clear_position();
  object->mutable_anchor()->set_x(1000);
  object->mutable_anchor()->set_y(2000);
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1 && document.pictures(0).parent().ref() == "#/body",
          "a text document's chart is placed by its anchor as it arrives");
  require(document.tables_size() == 1 && document.tables(0).data().num_rows() == 4,
          "and binds its series table at once");
  require(document.pictures(0).prov(0).bbox().t() == 2000,
          "the anchor is the box's origin on its page");
}

}  // namespace docling_map_test
