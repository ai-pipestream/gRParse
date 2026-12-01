#include "iwa_tables.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cell_format.h"
#include "grparse/office_fold/grid_cells.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse::iwork {
namespace {

// Message types across TSWP, TSD, TST, TP, and KN archives.
constexpr uint32_t kKnDocumentArchive = 1;
constexpr uint32_t kKnShowArchive = 2;
constexpr uint32_t kKnSlideNodeArchive = 4;
constexpr uint32_t kKnSlideArchive = 5;
constexpr uint32_t kKnPlaceholderArchive = 7;
constexpr uint32_t kTswpStorageArchive = 2001;
constexpr uint32_t kTswpDrawableAttachment = 2003;
constexpr uint32_t kTswpShapeInfo = 2011;
constexpr uint32_t kTsdGroupArchive = 3008;
constexpr uint32_t kTstTabularInfo = 6000;
constexpr uint32_t kTstTableModel = 6001;
constexpr uint32_t kTstTile = 6002;
constexpr uint32_t kTstDataList = 6005;
constexpr uint32_t kTstTextRef = 6218;
constexpr uint32_t kTpDocumentArchive = 10000;

// Packed cell versions and types (docling.backend.iwork.cells).
constexpr uint8_t kCellVersionLegacy = 4;
constexpr uint8_t kCellVersionCurrent = 5;
constexpr uint8_t kCellTypeEmpty = 0;
constexpr uint8_t kCellTypeNumber = 2;
constexpr uint8_t kCellTypeText = 3;
constexpr uint8_t kCellTypeDate = 5;
constexpr uint8_t kCellTypeBool = 6;
constexpr uint8_t kCellTypeDuration = 7;
constexpr uint8_t kCellTypeRichText = 9;
constexpr uint8_t kCellTypeCurrency = 10;

constexpr size_t kCellFlagsOffsetLegacy = 4;
constexpr size_t kCellFlagsOffsetCurrent = 8;
constexpr size_t kCellValuesOffset = 12;

constexpr uint32_t kCellFlagDecimal = 0x1u;
constexpr uint32_t kCellFlagDouble = 0x2u;
constexpr uint32_t kCellFlagSeconds = 0x4u;
constexpr uint32_t kCellFlagString = 0x8u;
constexpr uint32_t kCellFlagRichText = 0x10u;
constexpr uint32_t kCellFlagCellStyle = 0x20u;

uint32_t read_u32_le(std::string_view buf, size_t at) {
  return static_cast<uint8_t>(buf[at]) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 3])) << 24);
}

int16_t read_i16_le(std::string_view buf, size_t at) {
  const uint16_t raw = static_cast<uint8_t>(buf[at]) |
                       static_cast<uint16_t>(static_cast<uint8_t>(buf[at + 1]) << 8);
  return static_cast<int16_t>(raw);
}

double read_f64_le(std::string_view buf, size_t at) {
  uint64_t bits = 0;
  for (size_t i = 0; i < 8; ++i) {
    bits |= static_cast<uint64_t>(static_cast<uint8_t>(buf[at + i])) << (8 * i);
  }
  double val = 0.0;
  std::memcpy(&val, &bits, sizeof(val));
  return val;
}

float read_f32_le(std::string_view buf) {
  uint32_t bits = read_u32_le(buf, 0);
  float val = 0.0f;
  std::memcpy(&val, &bits, sizeof(val));
  return val;
}

bool is_numeric_cell_type(uint8_t type) {
  return type == kCellTypeNumber || type == kCellTypeDate || type == kCellTypeBool ||
         type == kCellTypeDuration || type == kCellTypeCurrency;
}

struct DecodedCell {
  uint8_t type = kCellTypeEmpty;
  std::optional<DecodedDecimal128> decimal;
  std::optional<double> number;
  std::optional<std::string> text;
};

std::optional<DecodedCell> decode_v4_cell(std::string_view storage, size_t start,
                                          const SharedStrings& shared) {
  const auto cell_type = static_cast<uint8_t>(storage[start + 1]);
  const uint32_t flags = read_u32_le(storage, start + kCellFlagsOffsetLegacy);
  const size_t identifiers = static_cast<size_t>(std::popcount(flags));
  if (identifiers == 0) return std::nullopt;

  const bool numeric = is_numeric_cell_type(cell_type);
  const size_t length = kCellValuesOffset + 4u * identifiers + (numeric ? 8u : 0u);
  if (length > storage.size() - start) return std::nullopt;

  const size_t last = start + length - 4u;
  DecodedCell cell;
  cell.type = cell_type;
  if (numeric) {
    cell.number = read_f64_le(storage, last - 8u);
    return cell;
  }
  if (cell_type != kCellTypeText) return std::nullopt;
  auto found = shared.strings.find(read_u32_le(storage, last));
  if (found == shared.strings.end()) return std::nullopt;
  cell.text = found->second;
  return cell;
}

std::optional<DecodedCell> decode_v5_cell(std::string_view storage, size_t start,
                                          const SharedStrings& shared) {
  const auto cell_type = static_cast<uint8_t>(storage[start + 1]);
  const uint32_t flags = read_u32_le(storage, start + kCellFlagsOffsetCurrent);
  size_t offset = start + kCellValuesOffset;
  DecodedCell cell;
  cell.type = cell_type;

  constexpr std::pair<uint32_t, size_t> kWidths[] = {
      {kCellFlagDecimal, 16}, {kCellFlagDouble, 8},   {kCellFlagSeconds, 8},
      {kCellFlagString, 4},   {kCellFlagRichText, 4}, {kCellFlagCellStyle, 4},
  };
  for (const auto& [flag, width] : kWidths) {
    if ((flags & flag) == 0) continue;
    if (width > storage.size() - offset) return std::nullopt;
    if (flag == kCellFlagDecimal) {
      cell.decimal = decode_decimal128(storage.substr(offset, 16));
    } else if (flag == kCellFlagDouble || flag == kCellFlagSeconds) {
      cell.number = read_f64_le(storage, offset);
    } else if (flag == kCellFlagString) {
      if (auto it = shared.strings.find(read_u32_le(storage, offset)); it != shared.strings.end()) {
        cell.text = it->second;
      }
    } else if (flag == kCellFlagRichText) {
      if (auto it = shared.rich_text.find(read_u32_le(storage, offset));
          it != shared.rich_text.end()) {
        cell.text = it->second;
      }
    }
    offset += width;
  }
  return cell;
}

std::string trim_ascii(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' ||
                        s.front() == '\r')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

std::string storage_text(const FieldMap& storage_fields) {
  std::string out;
  auto it = storage_fields.find(3);
  if (it == storage_fields.end()) return out;
  for (const WireValue& val : it->second) {
    if (val.is_bytes) out += val.bytes;
  }
  return out;
}

SharedStrings read_shared_strings(const FieldMap& store,
                                  const std::map<uint64_t, IwaObject>& objects) {
  SharedStrings result;
  const auto load_list = [&](uint32_t store_field, bool rich) {
    const auto list_id = reference_field(store, store_field);
    if (!list_id.has_value()) return;
    auto list_it = objects.find(*list_id);
    if (list_it == objects.end() || list_it->second.message_type != kTstDataList) return;

    std::vector<const std::string*> payloads{&list_it->second.payload};
    for (uint64_t seg_id : reference_list(safe_wire_fields(list_it->second.payload), 4)) {
      if (auto seg_it = objects.find(seg_id); seg_it != objects.end()) {
        payloads.push_back(&seg_it->second.payload);
      }
    }
    for (const std::string* payload : payloads) {
      FieldMap list_fields = safe_wire_fields(*payload);
      auto entries_it = list_fields.find(3);
      if (entries_it == list_fields.end()) continue;
      for (const WireValue& entry_val : entries_it->second) {
        if (!entry_val.is_bytes) continue;
        FieldMap entry = safe_wire_fields(entry_val.bytes);
        const auto key = first_varint(entry, 1);
        if (!key.has_value()) continue;
        if (!rich) {
          if (const std::string* s = first_bytes(entry, 3); s != nullptr) {
            result.strings[static_cast<uint32_t>(*key)] = *s;
          }
        } else {
          const auto ref_id = reference_field(entry, 9);
          if (!ref_id.has_value()) continue;
          auto ind_it = objects.find(*ref_id);
          if (ind_it == objects.end() || ind_it->second.message_type != kTstTextRef) continue;
          const auto storage_id = reference_field(safe_wire_fields(ind_it->second.payload), 1);
          if (!storage_id.has_value()) continue;
          auto st_it = objects.find(*storage_id);
          if (st_it == objects.end() || st_it->second.message_type != kTswpStorageArchive) continue;
          std::string text = trim_ascii(storage_text(safe_wire_fields(st_it->second.payload)));
          if (!text.empty()) result.rich_text[static_cast<uint32_t>(*key)] = std::move(text);
        }
      }
    }
  };
  load_list(4, false);
  load_list(17, true);
  return result;
}

std::optional<docv1::TableData> build_iwa_table(const IwaObject& model,
                                                const std::map<uint64_t, IwaObject>& objects) {
  const FieldMap fields = safe_wire_fields(model.payload);
  const auto num_rows_u64 = first_varint(fields, 6);
  const auto num_cols_u64 = first_varint(fields, 7);
  const std::string* store_raw = first_bytes(fields, 4);
  if (!num_rows_u64.has_value() || !num_cols_u64.has_value() || *num_rows_u64 == 0 ||
      *num_cols_u64 == 0 || *num_rows_u64 > 65535 || *num_cols_u64 > 65535 ||
      store_raw == nullptr) {
    return std::nullopt;
  }
  const int num_rows = static_cast<int>(*num_rows_u64);
  const int num_cols = static_cast<int>(*num_cols_u64);
  const int header_rows = static_cast<int>(first_varint(fields, 9).value_or(0));

  const FieldMap store = safe_wire_fields(*store_raw);
  const SharedStrings shared = read_shared_strings(store, objects);
  const std::string* tiles_container = first_bytes(store, 3);
  if (tiles_container == nullptr) return std::nullopt;

  docv1::TableData table;
  table.set_num_rows(num_rows);
  table.set_num_cols(num_cols);

  const FieldMap tile_list = safe_wire_fields(*tiles_container);
  if (auto entries = tile_list.find(1); entries != tile_list.end()) {
    for (const WireValue& tile_entry_val : entries->second) {
      if (!tile_entry_val.is_bytes) continue;
      const FieldMap parsed = safe_wire_fields(tile_entry_val.bytes);
      const int first_row = static_cast<int>(first_varint(parsed, 1).value_or(0));
      const auto tile_id = reference_field(parsed, 2);
      if (!tile_id.has_value()) continue;
      auto tile_it = objects.find(*tile_id);
      if (tile_it == objects.end() || tile_it->second.message_type != kTstTile) continue;

      const FieldMap tile_fields = safe_wire_fields(tile_it->second.payload);
      auto rows_it = tile_fields.find(5);
      if (rows_it == tile_fields.end()) continue;
      for (const WireValue& row_val : rows_it->second) {
        if (!row_val.is_bytes) continue;
        const FieldMap row_map = safe_wire_fields(row_val.bytes);
        const auto row_idx = first_varint(row_map, 1);
        if (!row_idx.has_value()) continue;
        const int row = first_row + static_cast<int>(*row_idx);
        if (row < 0 || row >= num_rows) continue;

        const std::string* row_storage = first_bytes(row_map, 6);
        const std::string* row_offsets = first_bytes(row_map, 7);
        size_t scale = first_varint(row_map, 8).value_or(0) != 0 ? 4u : 1u;
        if (row_storage == nullptr || row_offsets == nullptr) {
          row_storage = first_bytes(row_map, 3);
          row_offsets = first_bytes(row_map, 4);
          scale = 1u;
        }
        if (row_storage == nullptr || row_offsets == nullptr) continue;

        const size_t cols_in_offsets = row_offsets->size() / 2u;
        for (size_t col = 0; col < cols_in_offsets && static_cast<int>(col) < num_cols; ++col) {
          const int16_t raw_off = read_i16_le(*row_offsets, col * 2u);
          if (raw_off < 0) continue;
          const size_t cell_start = static_cast<size_t>(raw_off) * scale;
          docv1::TableCell candidate;
          if (!populate_iwa_table_cell(*row_storage, cell_start, shared, &candidate)) continue;
          candidate.set_start_row_offset_idx(row);
          candidate.set_end_row_offset_idx(row + 1);
          candidate.set_start_col_offset_idx(static_cast<int>(col));
          candidate.set_end_col_offset_idx(static_cast<int>(col) + 1);
          candidate.set_row_span(1);
          candidate.set_col_span(1);
          candidate.set_column_header(row < header_rows);
          *table.add_table_cells() = std::move(candidate);
        }
      }
    }
  }
  if (table.table_cells_size() == 0) return std::nullopt;
  office_fold::fill_grid_from_cells(&table);
  return table;
}

std::vector<std::pair<uint64_t, uint64_t>> attachment_runs(const FieldMap& storage_fields,
                                                           uint32_t field_no) {
  std::vector<std::pair<uint64_t, uint64_t>> runs;
  const std::string* table_raw = first_bytes(storage_fields, field_no);
  if (table_raw == nullptr) return runs;
  const FieldMap table = safe_wire_fields(*table_raw);
  auto it = table.find(1);
  if (it == table.end()) return runs;
  for (const WireValue& entry_val : it->second) {
    if (!entry_val.is_bytes) continue;
    const FieldMap entry = safe_wire_fields(entry_val.bytes);
    const auto idx = first_varint(entry, 1);
    const auto ref = reference_field(entry, 2);
    if (idx.has_value() && ref.has_value()) runs.emplace_back(*idx, *ref);
  }
  std::ranges::sort(runs, {}, &std::pair<uint64_t, uint64_t>::first);
  return runs;
}

void collect_referenced_ids(std::string_view payload, int depth, std::set<uint64_t>* found) {
  if (depth > 4) return;
  const FieldMap fields = safe_wire_fields(payload);
  for (const auto& [field_no, values] : fields) {
    (void)field_no;
    for (const WireValue& val : values) {
      if (!val.is_bytes) continue;
      if (val.bytes.size() <= 6) {
        if (auto target = read_tsp_reference(val.bytes); target.has_value()) {
          found->insert(*target);
        }
      } else {
        collect_referenced_ids(val.bytes, depth + 1, found);
      }
    }
  }
}

class IwaTableWalker {
 public:
  explicit IwaTableWalker(const std::map<uint64_t, IwaObject>& objects) : objects_(objects) {}

  void walk_storage(const IwaObject& storage, std::vector<docv1::TableData>* out) {
    const FieldMap fields = safe_wire_fields(storage.payload);
    for (const auto& [char_idx, id] : attachment_runs(fields, 9)) {
      (void)char_idx;
      walk_drawable(id, out);
    }
  }

  void walk_drawable(uint64_t id, std::vector<docv1::TableData>* out) {
    if (!emitted_.insert(id).second) return;
    auto it = objects_.find(id);
    if (it == objects_.end()) return;
    const IwaObject& obj = it->second;

    if (obj.message_type == kTswpDrawableAttachment) {
      if (auto anchored = reference_field(safe_wire_fields(obj.payload), 1); anchored.has_value()) {
        walk_drawable(*anchored, out);
      }
      return;
    }
    if (obj.message_type == kTstTabularInfo) {
      const auto model_id = reference_field(safe_wire_fields(obj.payload), 2);
      if (!model_id.has_value()) return;
      auto model_it = objects_.find(*model_id);
      if (model_it == objects_.end() || model_it->second.message_type != kTstTableModel) return;
      if (auto table = build_iwa_table(model_it->second, objects_); table.has_value()) {
        out->push_back(std::move(*table));
      }
      return;
    }
    if (obj.message_type == kTsdGroupArchive) {
      for (uint64_t child : reference_list(safe_wire_fields(obj.payload), 2)) {
        walk_drawable(child, out);
      }
      return;
    }
    if (obj.message_type == kTswpShapeInfo) {
      std::set<uint64_t> refs;
      collect_referenced_ids(obj.payload, 0, &refs);
      for (uint64_t ref_id : refs) {
        auto st_it = objects_.find(ref_id);
        if (st_it != objects_.end() && st_it->second.message_type == kTswpStorageArchive) {
          walk_storage(st_it->second, out);
        }
      }
    }
  }

 private:
  const std::map<uint64_t, IwaObject>& objects_;
  std::set<uint64_t> emitted_;
};

std::optional<std::pair<float, float>> read_tsp_point(const FieldMap& parent, uint32_t field_no) {
  const std::string* raw = first_bytes(parent, field_no);
  if (raw == nullptr) return std::nullopt;
  const FieldMap pt = safe_wire_fields(*raw);
  if (pt.size() != 2) return std::nullopt;
  const std::string* x = first_bytes(pt, 1);
  const std::string* y = first_bytes(pt, 2);
  if (x == nullptr || y == nullptr || x->size() != 4 || y->size() != 4) return std::nullopt;
  return std::make_pair(read_f32_le(*x), read_f32_le(*y));
}

std::optional<std::pair<float, float>> drawable_top_left(std::string_view payload) {
  std::string current(payload);
  for (int depth = 0; depth < 6; ++depth) {
    const FieldMap fields = safe_wire_fields(current);
    const auto pos = read_tsp_point(fields, 1);
    const auto size = read_tsp_point(fields, 2);
    if (pos.has_value() && size.has_value()) return std::make_pair(pos->second, pos->first);
    const std::string* super_msg = first_bytes(fields, 1);
    if (super_msg == nullptr) return std::nullopt;
    current = *super_msg;
  }
  return std::nullopt;
}

std::vector<size_t> slide_reading_order(
    const std::vector<std::optional<std::pair<float, float>>>& positions) {
  constexpr float kUnplaced = 1e9f;
  constexpr float kRowTolerance = 3.6f;
  struct Entry {
    float top;
    float left;
    size_t idx;
  };
  std::vector<Entry> entries;
  entries.reserve(positions.size());
  for (size_t i = 0; i < positions.size(); ++i) {
    entries.push_back({positions[i] ? positions[i]->first : kUnplaced,
                       positions[i] ? positions[i]->second : kUnplaced, i});
  }
  std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
    return a.top < b.top || (a.top == b.top && a.idx < b.idx);
  });
  std::vector<size_t> ordered;
  ordered.reserve(entries.size());
  std::vector<Entry> row;
  const auto flush_row = [&]() {
    std::ranges::sort(row, [](const Entry& a, const Entry& b) {
      return a.left < b.left || (a.left == b.left && a.idx < b.idx);
    });
    for (const Entry& e : row) ordered.push_back(e.idx);
    row.clear();
  };
  std::optional<float> previous_top;
  for (const Entry& e : entries) {
    if (previous_top.has_value() && e.top - *previous_top > kRowTolerance) flush_row();
    row.push_back(e);
    previous_top = e.top;
  }
  flush_row();
  return ordered;
}

}  // namespace

bool populate_iwa_table_cell(std::string_view row_storage, size_t start,
                             const SharedStrings& shared, docv1::TableCell* out) {
  out->Clear();
  if (start > row_storage.size() || row_storage.size() - start < kCellValuesOffset) return false;

  const auto version = static_cast<uint8_t>(row_storage[start]);
  std::optional<DecodedCell> decoded;
  if (version == kCellVersionLegacy) {
    decoded = decode_v4_cell(row_storage, start, shared);
  } else if (version == kCellVersionCurrent) {
    decoded = decode_v5_cell(row_storage, start, shared);
  }
  if (!decoded.has_value() || decoded->type == kCellTypeEmpty) return false;

  if (decoded->type == kCellTypeText || decoded->type == kCellTypeRichText) {
    if (!decoded->text.has_value()) return false;
    out->set_text(*decoded->text);
    return true;
  }
  if (decoded->type == kCellTypeNumber || decoded->type == kCellTypeCurrency) {
    if (decoded->decimal.has_value()) {
      populate_decimal128_cell(*decoded->decimal, out);
      return true;
    }
    if (decoded->number.has_value()) return populate_double_cell(*decoded->number, out);
    return false;
  }
  if (decoded->type == kCellTypeDate) {
    std::optional<double> secs = decoded->number;
    if (!secs.has_value() && decoded->decimal.has_value()) {
      secs = std::strtod(
          (decoded->decimal->negative ? "-" + decoded->decimal->digits : decoded->decimal->digits)
              .append("e" + std::to_string(decoded->decimal->exponent))
              .c_str(),
          nullptr);
    }
    return secs.has_value() && populate_apple_date_cell(*secs, out);
  }
  if (decoded->type == kCellTypeBool) {
    if (decoded->decimal.has_value()) {
      populate_apple_bool_cell(decoded->decimal->is_positive(), out);
      return true;
    }
    if (decoded->number.has_value() && std::isfinite(*decoded->number)) {
      populate_apple_bool_cell(*decoded->number > 0.0, out);
      return true;
    }
    return false;
  }
  if (decoded->type == kCellTypeDuration) {
    if (!decoded->number.has_value()) return false;
    auto rendered = format_apple_duration(*decoded->number);
    if (!rendered.has_value()) return false;
    out->set_text(std::move(*rendered));
    return true;
  }
  // Unknown cell type: never force into number, date, or boolean.
  return false;
}

ReadResult extract_pages_iwa_tables(const std::map<uint64_t, IwaObject>& objects) {
  ReadResult result;
  const IwaObject* doc = nullptr;
  for (const auto& [id, obj] : objects) {
    (void)id;
    if (obj.message_type == kTpDocumentArchive) {
      doc = &obj;
      break;
    }
  }
  if (doc == nullptr) {
    result.error = "Pages archive has no TP.DocumentArchive";
    return result;
  }
  const FieldMap doc_fields = safe_wire_fields(doc->payload);
  const auto body_id = reference_field(doc_fields, 4);
  const auto body_it = body_id.has_value() ? objects.find(*body_id) : objects.end();
  if (body_it == objects.end() || body_it->second.message_type != kTswpStorageArchive) {
    result.error = "Pages archive does not reference a body text storage";
    return result;
  }

  IwaTableWalker walker(objects);
  walker.walk_storage(body_it->second, &result.tables);
  if (const auto drawables_container = reference_field(doc_fields, 20);
      drawables_container.has_value()) {
    if (auto root_it = objects.find(*drawables_container); root_it != objects.end()) {
      std::set<uint64_t> refs;
      collect_referenced_ids(root_it->second.payload, 0, &refs);
      for (uint64_t id : refs) walker.walk_drawable(id, &result.tables);
    }
  }
  result.ok = true;
  return result;
}

ReadResult extract_keynote_iwa_tables(const std::map<uint64_t, IwaObject>& objects) {
  ReadResult result;
  const IwaObject* doc = nullptr;
  for (const auto& [id, obj] : objects) {
    (void)id;
    if (obj.message_type == kKnDocumentArchive) {
      doc = &obj;
      break;
    }
  }
  if (doc == nullptr) {
    result.error = "Keynote archive has no KN.DocumentArchive";
    return result;
  }
  const auto show_id = reference_field(safe_wire_fields(doc->payload), 2);
  const auto show_it = show_id.has_value() ? objects.find(*show_id) : objects.end();
  if (show_it == objects.end() || show_it->second.message_type != kKnShowArchive) {
    result.error = "Keynote archive has no KN.ShowArchive";
    return result;
  }

  IwaTableWalker walker(objects);
  const FieldMap show_fields = safe_wire_fields(show_it->second.payload);
  const std::string* slide_tree = first_bytes(show_fields, 3);
  if (slide_tree != nullptr) {
    for (uint64_t node_id : reference_list(safe_wire_fields(*slide_tree), 2)) {
      auto node_it = objects.find(node_id);
      if (node_it == objects.end() || node_it->second.message_type != kKnSlideNodeArchive) continue;
      const auto slide_id = reference_field(safe_wire_fields(node_it->second.payload), 2);
      if (!slide_id.has_value()) continue;
      auto slide_it = objects.find(*slide_id);
      if (slide_it == objects.end() || slide_it->second.message_type != kKnSlideArchive) continue;

      const FieldMap slide_fields = safe_wire_fields(slide_it->second.payload);
      const std::optional<uint64_t> number_id = reference_field(slide_fields, 20);
      std::vector<uint64_t> raw_ids;
      for (uint32_t placeholder_field : {5u, 6u}) {
        if (auto pid = reference_field(slide_fields, placeholder_field); pid.has_value()) {
          raw_ids.push_back(*pid);
        }
      }
      for (uint64_t did : reference_list(slide_fields, 7)) raw_ids.push_back(did);

      std::vector<uint64_t> unique_ids;
      std::vector<std::optional<std::pair<float, float>>> positions;
      std::set<uint64_t> seen;
      for (uint64_t id : raw_ids) {
        if ((number_id.has_value() && id == *number_id) || !seen.insert(id).second) continue;
        unique_ids.push_back(id);
        auto d_it = objects.find(id);
        positions.push_back(d_it != objects.end() ? drawable_top_left(d_it->second.payload)
                                                  : std::nullopt);
      }
      for (size_t pos : slide_reading_order(positions)) {
        const uint64_t id = unique_ids[pos];
        auto d_it = objects.find(id);
        if (d_it != objects.end() && d_it->second.message_type == kKnPlaceholderArchive) {
          const std::string* shape = first_bytes(safe_wire_fields(d_it->second.payload), 1);
          if (shape == nullptr) continue;
          const auto st_id = reference_field(safe_wire_fields(*shape), 2);
          if (!st_id.has_value()) continue;
          auto st_it = objects.find(*st_id);
          if (st_it != objects.end() && st_it->second.message_type == kTswpStorageArchive) {
            walker.walk_storage(st_it->second, &result.tables);
          }
          continue;
        }
        walker.walk_drawable(id, &result.tables);
      }
    }
  }
  result.ok = true;
  return result;
}

}  // namespace grparse::iwork
