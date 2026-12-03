#include "grparse/table_cell_offsets.h"

#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

#include "grparse/collector_coordinator.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;

std::optional<std::string> cell_error(const docv1::TableCell& cell, const std::string& path) {
  const struct {
    const char* name;
    int value;
  } offsets[] = {
      {"start_row_offset_idx", cell.start_row_offset_idx()},
      {"end_row_offset_idx", cell.end_row_offset_idx()},
      {"start_col_offset_idx", cell.start_col_offset_idx()},
      {"end_col_offset_idx", cell.end_col_offset_idx()},
  };
  for (const auto& offset : offsets) {
    if (offset.value < 0) {
      return path + "." + offset.name + " (" + std::to_string(offset.value) + ") must be >= 0";
    }
  }
  if (cell.end_row_offset_idx() < cell.start_row_offset_idx()) {
    return path + ".end_row_offset_idx (" + std::to_string(cell.end_row_offset_idx()) +
           ") must be >= start_row_offset_idx (" +
           std::to_string(cell.start_row_offset_idx()) + ")";
  }
  if (cell.end_col_offset_idx() < cell.start_col_offset_idx()) {
    return path + ".end_col_offset_idx (" + std::to_string(cell.end_col_offset_idx()) +
           ") must be >= start_col_offset_idx (" +
           std::to_string(cell.start_col_offset_idx()) + ")";
  }
  return std::nullopt;
}

std::optional<std::string> walk(const google::protobuf::Message& message, const std::string& path) {
  if (const auto* cell = dynamic_cast<const docv1::TableCell*>(&message)) {
    return cell_error(*cell, path);
  }
  const google::protobuf::Reflection* reflection = message.GetReflection();
  std::vector<const google::protobuf::FieldDescriptor*> fields;
  reflection->ListFields(message, &fields);
  for (const auto* field : fields) {
    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
    const std::string field_path =
        path.empty() ? std::string(field->name()) : path + "." + std::string(field->name());
    if (field->is_map()) {
      // A map entry's value can be a message that holds cells (pages hold
      // none today); entries are walked by index like a repeated field.
      const int size = reflection->FieldSize(message, field);
      const auto* value_field = field->message_type()->map_value();
      if (value_field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
      for (int index = 0; index < size; ++index) {
        const auto& entry = reflection->GetRepeatedMessage(message, field, index);
        const auto& value = entry.GetReflection()->GetMessage(entry, value_field);
        if (auto error = walk(value, field_path + "[" + std::to_string(index) + "]")) {
          return error;
        }
      }
    } else if (field->is_repeated()) {
      const int size = reflection->FieldSize(message, field);
      for (int index = 0; index < size; ++index) {
        if (auto error = walk(reflection->GetRepeatedMessage(message, field, index),
                              field_path + "[" + std::to_string(index) + "]")) {
          return error;
        }
      }
    } else if (auto error = walk(reflection->GetMessage(message, field), field_path)) {
      return error;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::string> table_cell_offset_error(const docv1::Document& document) {
  return walk(document, std::string());
}

std::optional<std::string> table_data_offset_error(const docv1::TableData& table) {
  return walk(table, std::string());
}

bool reject_invalid_table_cells(CollectorOutcome* outcome) {
  if (outcome == nullptr || !outcome->success) return false;
  auto error = table_cell_offset_error(outcome->document);
  if (!error.has_value()) return false;
  outcome->success = false;
  outcome->code = grpc::StatusCode::INVALID_ARGUMENT;
  outcome->error = "collector returned an invalid TableCell: " + std::move(*error);
  return true;
}

}  // namespace grparse
