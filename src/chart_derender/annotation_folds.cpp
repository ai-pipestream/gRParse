// One enrich answer written into the document, a function per kind of answer.

#include "grparse/chart_derender.h"

#include <algorithm>
#include <string>

#include <google/protobuf/repeated_ptr_field.h>

#include "grparse/arena_ref.h"
#include "grparse/table_cell_offsets.h"
#include "enrich_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;

using namespace enrich;

docv1::PictureItem* enrich::picture_for(const std::string& self_ref, docv1::Document* document) {
  for (docv1::PictureItem& picture : *document->mutable_pictures()) {
    if (!picture.self_ref().empty() && picture.self_ref() == self_ref) return &picture;
  }
  const auto index = arena_index(self_ref, "#/pictures/");
  if (!index.has_value() || *index >= document->pictures_size()) return nullptr;
  docv1::PictureItem* picture = document->mutable_pictures(*index);
  return picture->self_ref().empty() ? picture : nullptr;
}

namespace {

int cells_extent(const docv1::TableData& data, bool rows) {
  int extent = 0;
  for (const docv1::TableCell& cell : data.table_cells()) {
    extent = std::max(extent, rows ? cell.end_row_offset_idx() : cell.end_col_offset_idx());
    extent = std::max(extent, 1 + (rows ? cell.start_row_offset_idx()
                                        : cell.start_col_offset_idx()));
  }
  return extent;
}

// The table as the wire carries it, with the grid extent stated even when
// the peer left num_rows and num_cols at zero.
docv1::TableData normalized_table(const docv1::TableData& table) {
  docv1::TableData data = table;
  if (data.num_rows() == 0) data.set_num_rows(cells_extent(data, true));
  if (data.num_cols() == 0) data.set_num_cols(cells_extent(data, false));
  return data;
}

bool empty_table(const docv1::TableData& table) {
  if (!table.table_cells().empty()) return false;
  return std::ranges::all_of(table.grid(), [](const docv1::TableRow& row) {
    return row.cells().empty();
  });
}

// One GenerationSource per (model, endpoint) on a picture: a chart whose
// table, summary and code came from the same model names that model once.
void add_generation_source(const std::string& model, const std::string& endpoint,
                           docv1::PictureItem* picture) {
  for (const docv1::SourceType& source : picture->source()) {
    if (source.has_generation() && source.generation().model() == model &&
        source.generation().endpoint() == endpoint) {
      return;
    }
  }
  docv1::GenerationSource* generation = picture->add_source()->mutable_generation();
  generation->set_model(model);
  if (!endpoint.empty()) generation->set_endpoint(endpoint);
}

}  // namespace

bool fold_chart_table(const enrichv1::ItemAnnotation& annotation, const std::string& endpoint,
                      docv1::Document* document) {
  if (!annotation.has_chart_table() || empty_table(annotation.chart_table().table()) ||
      table_data_offset_error(annotation.chart_table().table()).has_value()) {
    return false;
  }
  docv1::PictureItem* target = picture_for(annotation.self_ref(), document);
  // A picture that already carries a table (an office chart, or an earlier
  // answer for the same picture) keeps it: the fold is applied once.
  if (target == nullptr || has_tabular_chart(*target)) return false;
  const enrichv1::ChartTable& chart = annotation.chart_table();
  const docv1::TableData data = normalized_table(chart.table());

  docv1::PictureTabularChartData* tabular =
      target->add_annotations()->mutable_tabular_chart();
  tabular->set_title(chart.title());
  *tabular->mutable_chart_data() = data;

  // Meta is the export contract; the model that produced the table is its
  // created_by, so a reader can tell a derendered table from a live one.
  docv1::TabularChartMetaField* meta = target->mutable_meta()->mutable_tabular_chart();
  if (!annotation.model().empty()) meta->set_created_by(annotation.model());
  if (!chart.title().empty()) meta->set_title(chart.title());
  *meta->mutable_chart_data() = data;

  add_generation_source(annotation.model(), endpoint, target);
  return true;
}

bool fold_chart_summary(const enrichv1::ItemAnnotation& annotation, const std::string& endpoint,
                        docv1::Document* document) {
  if (!annotation.has_chart_summary() || annotation.chart_summary().text().empty()) return false;
  docv1::PictureItem* target = picture_for(annotation.self_ref(), document);
  if (target == nullptr) return false;
  if (target->has_meta() && target->meta().has_description() &&
      !target->meta().description().text().empty()) {
    return false;
  }
  // Docling stores chart2summary as the picture's DescriptionMetaField; the
  // description annotation keeps the legacy list in step, as the picture
  // description fold does.
  docv1::DescriptionMetaField* meta = target->mutable_meta()->mutable_description();
  meta->set_text(annotation.chart_summary().text());
  if (!annotation.model().empty()) meta->set_created_by(annotation.model());
  auto* note = target->add_annotations()->mutable_description();
  note->set_text(annotation.chart_summary().text());
  if (!annotation.model().empty()) note->set_provenance(annotation.model());
  add_generation_source(annotation.model(), endpoint, target);
  return true;
}

bool fold_chart_code(const enrichv1::ItemAnnotation& annotation, const std::string& endpoint,
                     docv1::Document* document) {
  if (!annotation.has_chart_code() || annotation.chart_code().text().empty()) return false;
  docv1::PictureItem* target = picture_for(annotation.self_ref(), document);
  if (target == nullptr) return false;
  if (target->has_meta() && target->meta().has_code() && !target->meta().code().text().empty()) {
    return false;
  }
  // Docling stores chart2code as the picture's CodeMetaField (Python).
  docv1::CodeMetaField* meta = target->mutable_meta()->mutable_code();
  meta->set_text(annotation.chart_code().text());
  meta->set_language(annotation.chart_code().language() == docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED
                         ? docv1::CODE_LANGUAGE_LABEL_PYTHON
                         : annotation.chart_code().language());
  if (!annotation.model().empty()) meta->set_created_by(annotation.model());
  add_generation_source(annotation.model(), endpoint, target);
  return true;
}

bool fold_picture_description(const enrichv1::ItemAnnotation& annotation,
                              const std::string& endpoint, docv1::Document* document) {
  if (!annotation.has_description() || annotation.description().text().empty()) return false;
  docv1::PictureItem* target = picture_for(annotation.self_ref(), document);
  if (target == nullptr) return false;
  if (target->has_meta() && target->meta().has_description() &&
      !target->meta().description().text().empty()) {
    return false;
  }
  docv1::DescriptionMetaField* meta = target->mutable_meta()->mutable_description();
  meta->set_text(annotation.description().text());
  if (!annotation.model().empty()) meta->set_created_by(annotation.model());
  auto* note = target->add_annotations()->mutable_description();
  note->set_text(annotation.description().text());
  add_generation_source(annotation.model(), endpoint, target);
  return true;
}

docv1::BaseTextItem* enrich::text_item_for(const std::string& self_ref, docv1::Document* document) {
  for (docv1::BaseTextItem& item : *document->mutable_texts()) {
    if (item.has_code() && item.code().self_ref() == self_ref) return &item;
    if (item.has_formula() && item.formula().base().self_ref() == self_ref) return &item;
    if (item.has_text() && item.text().base().self_ref() == self_ref) return &item;
    if (item.has_section_header() && item.section_header().base().self_ref() == self_ref) {
      return &item;
    }
  }
  const auto index = arena_index(self_ref, "#/texts/");
  if (!index.has_value() || *index >= document->texts_size()) return nullptr;
  return document->mutable_texts(*index);
}

namespace {

// The element's generation was cancelled for repeating itself: its source
// names the model with a REPETITION truncation, once per model.
void mark_repetition_truncated(const std::string& model,
                               google::protobuf::RepeatedPtrField<docv1::SourceType>* sources) {
  for (docv1::SourceType& source : *sources) {
    if (source.has_generation() && source.generation().model() == model) {
      source.mutable_generation()->set_truncation(docv1::GENERATION_TRUNCATION_REPETITION);
      return;
    }
  }
  docv1::GenerationSource* generation = sources->Add()->mutable_generation();
  generation->set_model(model);
  generation->set_truncation(docv1::GENERATION_TRUNCATION_REPETITION);
}

}  // namespace

bool fold_code_annotation(const enrichv1::ItemAnnotation& annotation,
                          docv1::Document* document) {
  if (!annotation.has_code() || annotation.code().text().empty()) return false;
  docv1::BaseTextItem* item = text_item_for(annotation.self_ref(), document);
  if (item == nullptr || !item->has_code()) return false;
  item->mutable_code()->set_text(annotation.code().text());
  if (annotation.code().language() != docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED) {
    item->mutable_code()->set_code_language(annotation.code().language());
  }
  if (!annotation.code().language_raw().empty()) {
    item->mutable_code()->set_code_language_raw(annotation.code().language_raw());
  }
  if (annotation.code().truncated_on_repetition()) {
    mark_repetition_truncated(annotation.model(), item->mutable_code()->mutable_source());
  }
  return true;
}

bool fold_formula_annotation(const enrichv1::ItemAnnotation& annotation,
                             docv1::Document* document) {
  if (!annotation.has_formula() || annotation.formula().text().empty()) return false;
  docv1::BaseTextItem* item = text_item_for(annotation.self_ref(), document);
  if (item == nullptr || !item->has_formula()) return false;
  item->mutable_formula()->mutable_base()->set_text(annotation.formula().text());
  if (annotation.formula().truncated_on_repetition()) {
    mark_repetition_truncated(annotation.model(),
                              item->mutable_formula()->mutable_base()->mutable_source());
  }
  return true;
}

}  // namespace grparse
