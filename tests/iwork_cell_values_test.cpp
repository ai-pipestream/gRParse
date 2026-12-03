// Pages and Keynote typed table cell contract (#517, docling #5215):
//   - Number cells populate TableCell.value (CellValue.decimal for IEEE
//     754-2008 decimal128 in TST v5; CellValue.number for IEEE binary64 in TST
//     v4/v5 and iWork '09 sf:n / sf:rn) alongside TableCell.text.
//   - Date cells populate TableCell.value.datetime (CivilDateTime from the
//     Apple 2001-01-01 00:00:00 epoch, no invented timezone) alongside
//     TableCell.text ("YYYY-MM-DD HH:MM:SS").
//   - Checkbox / boolean cells populate TableCell.value.boolean alongside
//     TableCell.text ("True" / "False").
//   - Plain text, rich text, duration, empty, and unknown or unsupported cell
//     kinds are never silently forced into number, date, or boolean.
//   - Round-trips parsed Pages and Keynote tables over an in-process gRPC
//     DocumentParserService server with STRUCTURE_VALIDATION_ENFORCE (pure
//     protobuf, no JSON bridge).

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <miniz.h>
#include <opencv2/core.hpp>

#include "../src/targets/zip_writer.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_parser_service.h"
#include "grparse/iwork_tables.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace markupv1 = ai::pipestream::markup::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse::targets::BundleFile;
using grparse::targets::write_zip;
using grparse_test::require;
using grparse_test::require_equal;

// ---- Synthetic IWA / Snappy / TST builders ----------------------------------

void append_varint(std::string* out, uint64_t value) {
  while (value >= 0x80u) {
    out->push_back(static_cast<char>((value & 0x7fu) | 0x80u));
    value >>= 7;
  }
  out->push_back(static_cast<char>(value));
}

void append_tag(std::string* out, uint32_t field_no, uint32_t wire_type) {
  append_varint(out, (static_cast<uint64_t>(field_no) << 3) | wire_type);
}

void append_u64_field(std::string* out, uint32_t field_no, uint64_t value) {
  append_tag(out, field_no, 0);
  append_varint(out, value);
}

void append_bytes_field(std::string* out, uint32_t field_no, std::string_view bytes) {
  append_tag(out, field_no, 2);
  append_varint(out, bytes.size());
  out->append(bytes);
}

std::string tsp_ref(uint64_t id) {
  std::string msg;
  append_u64_field(&msg, 1, id);
  return msg;
}

void append_ref_field(std::string* out, uint32_t field_no, uint64_t target_id) {
  append_bytes_field(out, field_no, tsp_ref(target_id));
}

void put_u16_le(std::string* out, uint16_t v) {
  out->push_back(static_cast<char>(v & 0xffu));
  out->push_back(static_cast<char>((v >> 8) & 0xffu));
}

void put_u32_le(std::string* out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
}

void put_f64_le(std::string* out, double v) {
  uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((bits >> (8 * i)) & 0xffu));
}

// Encodes (-1)^negative * coeff * 10^exponent as IEEE 754-2008 BID decimal128.
std::string encode_decimal128(bool negative, uint64_t coeff, int exponent) {
  constexpr int kBias = 6176;
  const auto biased = static_cast<uint32_t>(exponent + kBias);
  std::string out(16, '\0');
  for (int i = 0; i < 8; ++i) {
    out[static_cast<size_t>(i)] = static_cast<char>((coeff >> (8 * i)) & 0xffu);
  }
  out[14] = static_cast<char>((biased & 0x7fu) << 1);
  out[15] = static_cast<char>(((biased >> 7) & 0x7fu) | (negative ? 0x80u : 0x00u));
  return out;
}

std::string pack_v5_decimal_cell(uint8_t cell_type, bool negative, uint64_t coeff, int exponent) {
  std::string cell(12, '\0');
  cell[0] = 5;
  cell[1] = static_cast<char>(cell_type);
  cell[8] = 0x01;  // CELL_FLAG_DECIMAL
  cell += encode_decimal128(negative, coeff, exponent);
  return cell;
}

std::string pack_v5_double_cell(uint8_t cell_type, uint32_t flag, double value) {
  std::string cell(8, '\0');
  cell[0] = 5;
  cell[1] = static_cast<char>(cell_type);
  put_u32_le(&cell, flag);
  put_f64_le(&cell, value);
  return cell;
}

std::string pack_v5_key_cell(uint8_t cell_type, uint32_t flag, uint32_t key) {
  std::string cell(8, '\0');
  cell[0] = 5;
  cell[1] = static_cast<char>(cell_type);
  put_u32_le(&cell, flag);
  put_u32_le(&cell, key);
  return cell;
}

std::string pack_v4_numeric_cell(uint8_t cell_type, double value) {
  std::string cell(4, '\0');
  cell[0] = 4;
  cell[1] = static_cast<char>(cell_type);
  put_u32_le(&cell, 0x01u);  // 1 identifier bit -> 12 + 8 + 4 = 24 bytes
  cell.append(4, '\0');      // bytes 8..11 of header
  put_f64_le(&cell, value);
  put_u32_le(&cell, 0u);
  return cell;
}

std::string pack_v4_text_cell(uint32_t string_key) {
  std::string cell(4, '\0');
  cell[0] = 4;
  cell[1] = 3;               // CELL_TYPE_TEXT
  put_u32_le(&cell, 0x01u);  // 1 identifier -> 12 + 4 = 16 bytes
  cell.append(4, '\0');
  put_u32_le(&cell, string_key);
  return cell;
}

// Wraps raw stream bytes into a valid single-literal Snappy block inside a
// 4-byte IWA chunk header (tag 0x00 + 24-bit LE length).
std::string wrap_iwa_snappy(std::string_view stream) {
  std::string block;
  append_varint(&block, stream.size());
  size_t pos = 0;
  while (pos < stream.size()) {
    const size_t chunk = std::min<size_t>(stream.size() - pos, 65536u);
    const size_t n = chunk - 1;
    if (n < 60) {
      block.push_back(static_cast<char>(n << 2));
    } else if (n <= 0xffu) {
      block.push_back(static_cast<char>(60u << 2));
      block.push_back(static_cast<char>(n));
    } else {
      block.push_back(static_cast<char>(61u << 2));
      put_u16_le(&block, static_cast<uint16_t>(n));
    }
    block.append(stream.substr(pos, chunk));
    pos += chunk;
  }
  std::string iwa;
  iwa.push_back('\x00');
  iwa.push_back(static_cast<char>(block.size() & 0xffu));
  iwa.push_back(static_cast<char>((block.size() >> 8) & 0xffu));
  iwa.push_back(static_cast<char>((block.size() >> 16) & 0xffu));
  iwa += block;
  return iwa;
}

void append_iwa_object(std::string* stream, uint64_t id, uint32_t msg_type,
                       std::string_view payload) {
  std::string msg_info;
  append_u64_field(&msg_info, 1, msg_type);
  append_u64_field(&msg_info, 3, payload.size());
  std::string archive_info;
  append_u64_field(&archive_info, 1, id);
  append_bytes_field(&archive_info, 2, msg_info);
  append_varint(stream, archive_info.size());
  *stream += archive_info;
  stream->append(payload);
}

std::string gzip_bytes(std::string_view raw) {
  const mz_uint flags = tdefl_create_comp_flags_from_zip_params(
      MZ_DEFAULT_LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY);
  size_t comp_len = 0;
  void* comp = tdefl_compress_mem_to_heap(raw.data(), raw.size(), &comp_len, flags);
  require(comp != nullptr, "tdefl_compress_mem_to_heap");
  const std::unique_ptr<void, void (*)(void*)> guard(comp, mz_free);

  std::string gz("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03", 10);
  gz.append(static_cast<const char*>(comp), comp_len);
  const auto crc = static_cast<uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(raw.data()), raw.size()));
  put_u32_le(&gz, crc);
  put_u32_le(&gz, static_cast<uint32_t>(raw.size()));
  return gz;
}

// Builds a TST table object graph (ids 100..106) with header row + typed rows:
//   Row 0 (header): "Metric" (plain string), "Detail" (rich text), "Active" (plain)
//   Row 1 (v5):     number 4650 (decimal128 46500e-1), date 2026-11-30 14:30:05
//                   (817741805.0s from 2001-01-01), checkbox True (1.0)
//   Row 2 (mix):    v4 number 42.5, v5 negative decimal -1234.56, checkbox False (0.0)
//   Row 3 (other):  duration 3661.0s ("1:01:01", no value), currency 99.95
//                   (decimal128), unknown cell_type=99 (dropped, not forced!)
void append_sample_tst_table(std::string* stream, uint64_t tabular_info_id) {
  std::string rich_storage;
  append_bytes_field(&rich_storage, 3, "  Detail  ");
  append_iwa_object(stream, 105, 2001, rich_storage);

  std::string text_ref;
  append_ref_field(&text_ref, 1, 105);
  append_iwa_object(stream, 106, 6218, text_ref);

  auto make_string_entry = [](uint32_t key, std::string_view s) {
    std::string e;
    append_u64_field(&e, 1, key);
    append_bytes_field(&e, 3, s);
    return e;
  };
  std::string str_list;
  append_bytes_field(&str_list, 3, make_string_entry(1, "Metric"));
  append_bytes_field(&str_list, 3, make_string_entry(2, "Active"));
  append_iwa_object(stream, 103, 6005, str_list);

  std::string rich_entry;
  append_u64_field(&rich_entry, 1, 10);
  append_ref_field(&rich_entry, 9, 106);
  std::string rich_list;
  append_bytes_field(&rich_list, 3, rich_entry);
  append_iwa_object(stream, 104, 6005, rich_list);

  const auto build_tile_row = [](uint32_t row_idx, const std::vector<std::string>& cells,
                                 bool wide_scaled) {
    std::string storage;
    std::string offsets;
    for (const std::string& c : cells) {
      if (c.empty()) {
        put_u16_le(&offsets, 0xffffu);
        continue;
      }
      if (wide_scaled) {
        while (storage.size() % 4u != 0) storage.push_back('\0');
        put_u16_le(&offsets, static_cast<uint16_t>(storage.size() / 4u));
      } else {
        put_u16_le(&offsets, static_cast<uint16_t>(storage.size()));
      }
      storage += c;
    }
    std::string row_msg;
    append_u64_field(&row_msg, 1, row_idx);
    if (wide_scaled) {
      append_bytes_field(&row_msg, 6, storage);
      append_bytes_field(&row_msg, 7, offsets);
      append_u64_field(&row_msg, 8, 1);
    } else {
      append_bytes_field(&row_msg, 3, storage);
      append_bytes_field(&row_msg, 4, offsets);
    }
    return row_msg;
  };

  std::string unknown_cell = pack_v5_double_cell(99, 0x02u, 777.0);  // unknown cell_type=99

  std::string tile;
  append_bytes_field(
      &tile, 5,
      build_tile_row(0,
                     {pack_v4_text_cell(1), pack_v5_key_cell(9, 0x10u, 10),
                      pack_v5_key_cell(3, 0x08u, 2)},
                     true));
  append_bytes_field(
      &tile, 5,
      build_tile_row(1,
                     {pack_v5_decimal_cell(2, false, 46500, -1),
                      pack_v5_double_cell(5, 0x04u, 817741805.0),
                      pack_v5_double_cell(6, 0x02u, 1.0)},
                     true));
  append_bytes_field(
      &tile, 5,
      build_tile_row(2,
                     {pack_v4_numeric_cell(2, 42.5),
                      pack_v5_decimal_cell(2, true, 123456, -2),
                      pack_v5_decimal_cell(6, false, 0, 0)},
                     false));
  append_bytes_field(
      &tile, 5,
      build_tile_row(3,
                     {pack_v5_double_cell(7, 0x04u, 3661.0),
                      pack_v5_decimal_cell(10, false, 9995, -2), unknown_cell},
                     true));
  append_iwa_object(stream, 102, 6002, tile);

  std::string tile_entry;
  append_u64_field(&tile_entry, 1, 0);
  append_ref_field(&tile_entry, 2, 102);
  std::string tiles_container;
  append_bytes_field(&tiles_container, 1, tile_entry);

  std::string store;
  append_bytes_field(&store, 3, tiles_container);
  append_ref_field(&store, 4, 103);
  append_ref_field(&store, 17, 104);

  std::string model;
  append_bytes_field(&model, 4, store);
  append_u64_field(&model, 6, 4);  // num_rows
  append_u64_field(&model, 7, 3);  // num_cols
  append_u64_field(&model, 9, 1);  // header_rows
  append_iwa_object(stream, 101, 6001, model);

  std::string info;
  append_ref_field(&info, 2, 101);
  append_iwa_object(stream, tabular_info_id, 6000, info);
}

std::string build_synthetic_pages_iwa_zip() {
  std::string doc_stream;
  append_sample_tst_table(&doc_stream, 100);

  // Attachment run anchoring drawable attachment 20 at character 0 of body storage 10.
  std::string attach_obj;
  append_ref_field(&attach_obj, 1, 100);
  append_iwa_object(&doc_stream, 20, 2003, attach_obj);

  std::string run_entry;
  append_u64_field(&run_entry, 1, 0);
  append_ref_field(&run_entry, 2, 20);
  std::string run_table;
  append_bytes_field(&run_table, 1, run_entry);

  std::string body_storage;
  append_bytes_field(&body_storage, 3, "\xEF\xBF\xBC\n");
  append_bytes_field(&body_storage, 9, run_table);
  append_iwa_object(&doc_stream, 10, 2001, body_storage);

  std::string tp_doc;
  append_ref_field(&tp_doc, 4, 10);
  append_iwa_object(&doc_stream, 1, 10000, tp_doc);

  return write_zip({{"Index/Document.iwa", wrap_iwa_snappy(doc_stream)}});
}

std::string build_synthetic_keynote_iwa_zip(bool nested_index_zip) {
  std::string slide_stream;
  append_sample_tst_table(&slide_stream, 100);

  std::string slide;
  append_ref_field(&slide, 7, 100);  // SLIDE_DRAWABLES_FIELD
  append_iwa_object(&slide_stream, 30, 5, slide);

  std::string slide_node;
  append_ref_field(&slide_node, 2, 30);
  append_iwa_object(&slide_stream, 20, 4, slide_node);

  std::string doc_stream;
  std::string tree;
  append_ref_field(&tree, 2, 20);
  std::string show;
  append_bytes_field(&show, 3, tree);
  append_iwa_object(&doc_stream, 2, 2, show);

  std::string kn_doc;
  append_ref_field(&kn_doc, 2, 2);
  append_iwa_object(&doc_stream, 1, 1, kn_doc);

  const std::vector<BundleFile> iwa_files = {
      {"Index/Document.iwa", wrap_iwa_snappy(doc_stream)},
      {"Index/Slide-1.iwa", wrap_iwa_snappy(slide_stream)},
  };
  if (!nested_index_zip) return write_zip(iwa_files);
  return write_zip({{"Deck/Index.zip", write_zip(iwa_files)}});
}

const docv1::TableCell* find_cell(const docv1::TableData& table, int row, int col) {
  for (const docv1::TableCell& c : table.table_cells()) {
    if (c.start_row_offset_idx() == row && c.start_col_offset_idx() == col) return &c;
  }
  return nullptr;
}

void assert_iwa_table_contract(const docv1::TableData& table, std::string_view label) {
  const std::string ctx(label);
  require_equal(table.num_rows(), 4, ctx + " num_rows");
  require_equal(table.num_cols(), 3, ctx + " num_cols");
  // 11 supported cells; row 3 col 2 had unknown cell_type=99 and must be dropped.
  require_equal(table.table_cells_size(), 11, ctx + " placed cell count");
  require(find_cell(table, 3, 2) == nullptr, ctx + " unknown cell_type=99 not forced");

  const auto* h0 = find_cell(table, 0, 0);
  const auto* h1 = find_cell(table, 0, 1);
  require(h0 != nullptr && h1 != nullptr, ctx + " header cells");
  require(h0->column_header() && !h0->has_value(), ctx + " plain header has no CellValue");
  require_equal(h0->text(), std::string("Metric"), ctx + " h0 text");
  require(h1->column_header() && !h1->has_value(), ctx + " rich header has no CellValue");
  require_equal(h1->text(), std::string("Detail"), ctx + " h1 rich text");

  // Row 1: decimal128 number 4650, Apple-epoch date 2026-11-30 14:30:05, checkbox True.
  const auto* num_dec = find_cell(table, 1, 0);
  require(num_dec != nullptr && !num_dec->column_header(), ctx + " r1c0 present");
  require_equal(num_dec->text(), std::string("4650"), ctx + " r1c0 text");
  require(num_dec->has_value(), ctx + " r1c0 has value");
  require(num_dec->value().kind_case() == docv1::CellValue::kDecimal, ctx + " r1c0 is decimal");
  require_equal(num_dec->value().decimal().unscaled(), std::string("4650"), ctx + " r1c0 unscaled");
  require_equal(num_dec->value().decimal().scale(), 0, ctx + " r1c0 scale");

  const auto* date_cell = find_cell(table, 1, 1);
  require(date_cell != nullptr && date_cell->has_value(), ctx + " r1c1 date present");
  require_equal(date_cell->text(), std::string("2026-11-30 14:30:05"), ctx + " r1c1 date text");
  require(date_cell->value().kind_case() == docv1::CellValue::kDatetime, ctx + " r1c1 is datetime");
  const docv1::CivilDateTime& dt = date_cell->value().datetime();
  require_equal(dt.year(), 2026, ctx + " year");
  require_equal(dt.month(), 11, ctx + " month");
  require_equal(dt.day(), 30, ctx + " day");
  require_equal(dt.hour(), 14, ctx + " hour");
  require_equal(dt.minute(), 30, ctx + " minute");
  require_equal(dt.second(), 5, ctx + " second");
  require(!dt.has_utc_offset_minutes(), ctx + " no invented timezone");

  const auto* cb_true = find_cell(table, 1, 2);
  require(cb_true != nullptr && cb_true->has_value(), ctx + " r1c2 checkbox true");
  require_equal(cb_true->text(), std::string("True"), ctx + " r1c2 text");
  require(cb_true->value().kind_case() == docv1::CellValue::kBoolean, ctx + " r1c2 is boolean");
  require(cb_true->value().boolean(), ctx + " r1c2 boolean == true");

  // Row 2: v4 IEEE double 42.5, v5 negative decimal -1234.56, checkbox False.
  const auto* v4_num = find_cell(table, 2, 0);
  require(v4_num != nullptr && v4_num->has_value(), ctx + " r2c0 v4 number");
  require_equal(v4_num->text(), std::string("42.5"), ctx + " r2c0 text");
  require(v4_num->value().kind_case() == docv1::CellValue::kNumber, ctx + " r2c0 is number");
  require(v4_num->value().number() == 42.5, ctx + " r2c0 number == 42.5");

  const auto* neg_dec = find_cell(table, 2, 1);
  require(neg_dec != nullptr && neg_dec->has_value(), ctx + " r2c1 negative decimal");
  require_equal(neg_dec->text(), std::string("-1234.56"), ctx + " r2c1 text");
  require(neg_dec->value().kind_case() == docv1::CellValue::kDecimal, ctx + " r2c1 is decimal");
  require_equal(neg_dec->value().decimal().unscaled(), std::string("-123456"),
                ctx + " r2c1 unscaled");
  require_equal(neg_dec->value().decimal().scale(), 2, ctx + " r2c1 scale");

  const auto* cb_false = find_cell(table, 2, 2);
  require(cb_false != nullptr && cb_false->has_value(), ctx + " r2c2 checkbox false");
  require_equal(cb_false->text(), std::string("False"), ctx + " r2c2 text");
  require(cb_false->value().kind_case() == docv1::CellValue::kBoolean, ctx + " r2c2 is boolean");
  require(!cb_false->value().boolean(), ctx + " r2c2 boolean == false");

  // Row 3: duration has text only (not forced into number/date/bool); currency is decimal.
  const auto* dur = find_cell(table, 3, 0);
  require(dur != nullptr, ctx + " r3c0 duration present");
  require_equal(dur->text(), std::string("1:01:01"), ctx + " r3c0 duration text");
  require(!dur->has_value(), ctx + " r3c0 duration NOT forced into CellValue");

  const auto* curr = find_cell(table, 3, 1);
  require(curr != nullptr && curr->has_value(), ctx + " r3c1 currency");
  require_equal(curr->text(), std::string("99.95"), ctx + " r3c1 text");
  require(curr->value().kind_case() == docv1::CellValue::kDecimal, ctx + " r3c1 is decimal");
}

void test_legacy_xml_pages_and_keynote() {
  constexpr std::string_view kTabularModel =
      "<sf:tabular-model sf:num-header-rows=\"1\">"
      "<sf:grid sf:numcols=\"3\" sf:numrows=\"3\">"
      "<sf:datasource>"
      "<sf:t><sf:ct sfa:s=\"Amount\"/></sf:t>"
      "<sf:t><sf:ct>When<sf:ghost-text>Template</sf:ghost-text></sf:ct></sf:t>"
      "<sf:t><sf:ct sfa:s=\"Done\"/></sf:t>"
      "<sf:n sf:v=\"4650\"/>"
      "<sf:d sf:cell-date=\"817741805\"/>"
      "<sf:cb sf:v=\"1\"/>"
      "<sf:f><sf:r><sf:rn sf:v=\"12.75\"/></sf:r></sf:f>"
      "<sf:unknown-kind sf:v=\"999\"/>"
      "<sf:cb sf:v=\"0\"/>"
      "</sf:datasource>"
      "</sf:grid>"
      "</sf:tabular-model>";

  const std::string pages_xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<sl:document xmlns:sl=\"http://developer.apple.com/namespaces/sl\" "
      "xmlns:sf=\"http://developer.apple.com/namespaces/sf\" "
      "xmlns:sfa=\"http://developer.apple.com/namespaces/sfa\">"
      "<sf:header><sf:tabular-model sf:num-header-rows=\"0\">"
      "<sf:grid sf:numcols=\"1\" sf:numrows=\"1\"><sf:datasource>"
      "<sf:n sf:v=\"9999\"/></sf:datasource></sf:grid></sf:tabular-model></sf:header>" +
      std::string(kTabularModel) + "</sl:document>";

  const std::string keynote_apxl =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<key:presentation xmlns:key=\"http://developer.apple.com/namespaces/keynote2\" "
      "xmlns:sf=\"http://developer.apple.com/namespaces/sf\" "
      "xmlns:sfa=\"http://developer.apple.com/namespaces/sfa\">"
      "<key:theme-list><sf:tabular-info>" +
      std::string(kTabularModel) +
      "</sf:tabular-info></key:theme-list>"
      "<key:slide-list><key:slide><key:page><sf:layers>"
      "<sf:proxy-master-layer><sf:drawables><sf:tabular-info>" +
      std::string(kTabularModel) +
      "</sf:tabular-info></sf:drawables></sf:proxy-master-layer>"
      "<sf:layer><sf:drawables><sf:tabular-info>" +
      std::string(kTabularModel) +
      "</sf:tabular-info></sf:drawables></sf:layer>"
      "</sf:layers></key:page></key:slide></key:slide-list>"
      "</key:presentation>";

  const auto pages =
      grparse::iwork::read_pages_tables(write_zip({{"index.xml.gz", gzip_bytes(pages_xml)}}));
  require(pages.ok, "legacy Pages index.xml.gz ok: " + pages.error);
  require_equal(static_cast<int>(pages.tables.size()), 1, "furniture table pruned in Pages '09");

  const auto keynote =
      grparse::iwork::read_keynote_tables(write_zip({{"index.apxl.gz", gzip_bytes(keynote_apxl)}}));
  require(keynote.ok, "legacy Keynote index.apxl.gz ok: " + keynote.error);
  require_equal(static_cast<int>(keynote.tables.size()), 1,
                "master and theme tables skipped in Keynote '09");

  for (const auto& [name, table] :
       {std::pair{"pages-09", pages.tables[0]}, std::pair{"keynote-09", keynote.tables[0]}}) {
    const std::string ctx(name);
    require_equal(find_cell(table, 0, 1)->text(), std::string("When"), ctx + " ghost-text pruned");
    require(!find_cell(table, 0, 1)->has_value(), ctx + " text cell has no value");

    const auto* n = find_cell(table, 1, 0);
    require(n->has_value() && n->value().kind_case() == docv1::CellValue::kNumber,
            ctx + " sf:n is number");
    require(n->value().number() == 4650.0, ctx + " sf:n == 4650");
    require_equal(n->text(), std::string("4650"), ctx + " sf:n text");

    const auto* d = find_cell(table, 1, 1);
    require(d->has_value() && d->value().kind_case() == docv1::CellValue::kDatetime,
            ctx + " sf:d is datetime");
    require_equal(d->value().datetime().year(), 2026, ctx + " sf:d year");
    require_equal(d->text(), std::string("2026-11-30 14:30:05"), ctx + " sf:d text");

    const auto* cb1 = find_cell(table, 1, 2);
    require(cb1->has_value() && cb1->value().kind_case() == docv1::CellValue::kBoolean &&
                cb1->value().boolean(),
            ctx + " sf:cb 1 is boolean true");
    require_equal(cb1->text(), std::string("True"), ctx + " sf:cb 1 text");

    const auto* fn = find_cell(table, 2, 0);
    require(fn->has_value() && fn->value().kind_case() == docv1::CellValue::kNumber &&
                fn->value().number() == 12.75,
            ctx + " sf:f/sf:rn is number 12.75");
    require_equal(fn->text(), std::string("12.75"), ctx + " sf:f/sf:rn text");

    const auto* unk = find_cell(table, 2, 1);
    require(unk != nullptr && unk->text().empty() && !unk->has_value(),
            ctx + " unknown XML cell keeps slot without forcing CellValue");

    const auto* cb0 = find_cell(table, 2, 2);
    require(cb0->has_value() && cb0->value().kind_case() == docv1::CellValue::kBoolean &&
                !cb0->value().boolean(),
            ctx + " sf:cb 0 is boolean false");
    require_equal(cb0->text(), std::string("False"), ctx + " sf:cb 0 text");
  }
}

void test_cell_edge_cases() {
  grparse::iwork::SharedStrings shared;
  docv1::TableCell cell;

  // Pre-2001 negative Apple-epoch date: 1999-12-31 23:59:59 (-31622401s from 2001-01-01).
  require(grparse::iwork::populate_iwa_table_cell(pack_v5_double_cell(5, 0x04u, -31622401.0), 0,
                                                  shared, &cell),
          "pre-2001 date cell");
  require_equal(cell.text(), std::string("1999-12-31 23:59:59"), "pre-2001 date text");
  require_equal(cell.value().datetime().year(), 1999, "pre-2001 year");
  require_equal(cell.value().datetime().month(), 12, "pre-2001 month");
  require_equal(cell.value().datetime().day(), 31, "pre-2001 day");

  // Non-finite decimal128 (0x78 NaN/Infinity combination) and non-finite double are rejected.
  std::string nan_dec(28, '\0');
  nan_dec[0] = 5;
  nan_dec[1] = 2;
  nan_dec[8] = 0x01;
  nan_dec[27] = '\x78';
  require(!grparse::iwork::populate_iwa_table_cell(nan_dec, 0, shared, &cell),
          "decimal128 NaN/Inf rejected");
  require(!grparse::iwork::populate_iwa_table_cell(
              pack_v5_double_cell(2, 0x02u, std::numeric_limits<double>::infinity()), 0, shared,
              &cell),
          "double infinity rejected");
  require(!grparse::iwork::populate_iwa_table_cell(pack_v5_double_cell(5, 0x04u, 1e20), 0, shared,
                                                   &cell),
          "out-of-range date rejected");

  // Unknown cell version (version 6) is rejected rather than guessed.
  std::string v6 = pack_v5_double_cell(2, 0x02u, 10.0);
  v6[0] = 6;
  require(!grparse::iwork::populate_iwa_table_cell(v6, 0, shared, &cell),
          "unknown cell version rejected");

  // Confirm collector gap stays honest (#278, #517): .pages and .key still route
  // to COLLECTOR_GRPARSE_CV until a full-document iWork collector is wired.
  require_equal(static_cast<int>(grparse::route_collector("report.pages", "")),
                static_cast<int>(parsev1::COLLECTOR_GRPARSE_CV),
                "Pages collector gap remains explicit");
  require_equal(static_cast<int>(grparse::route_collector("deck.key", "")),
                static_cast<int>(parsev1::COLLECTOR_GRPARSE_CV),
                "Keynote collector gap remains explicit");
}

// ---- Loopback gRPC round-trip through DocumentParserService -----------------

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

class LoopbackTableCollector final : public markupv1::MarkupParseService::Service {
 public:
  explicit LoopbackTableCollector(std::vector<docv1::TableData> tables)
      : tables_(std::move(tables)) {}

  grpc::Status ParseMarkup(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse, markupv1::ParseMarkupRequest>* stream)
      override {
    markupv1::ParseMarkupRequest request;
    while (stream->Read(&request)) {
    }

    docv1::Document doc;
    doc.set_schema_name("DoclingDocument");
    doc.set_version("1.10.0");
    doc.set_name("iwork-typed-cells");
    doc.mutable_body()->set_self_ref("#/body");
    doc.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
    doc.mutable_furniture()->set_self_ref("#/furniture");
    doc.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
    for (const docv1::TableData& data : tables_) {
      const std::string ref = "#/tables/" + std::to_string(doc.tables_size());
      docv1::TableItem* item = doc.add_tables();
      item->set_self_ref(ref);
      item->mutable_parent()->set_ref("#/body");
      item->set_content_layer(docv1::CONTENT_LAYER_BODY);
      item->set_label(docv1::DOC_ITEM_LABEL_TABLE);
      *item->mutable_data() = data;
      doc.mutable_body()->add_children()->set_ref(ref);
    }

    markupv1::ParseMarkupResponse doc_event;
    *doc_event.mutable_document() = std::move(doc);
    stream->Write(doc_event);

    markupv1::ParseMarkupResponse status_event;
    status_event.mutable_status();
    stream->Write(status_event);
    return grpc::Status::OK;
  }

 private:
  std::vector<docv1::TableData> tables_;
};

struct BoundServer {
  std::unique_ptr<grpc::Server> server;
  int port = 0;
  explicit BoundServer(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to bind loopback server");
  }
  ~BoundServer() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

void test_grpc_roundtrip_preserves_typed_cells(const docv1::TableData& pages_table,
                                               const docv1::TableData& keynote_table) {
  LoopbackTableCollector collector({pages_table, keynote_table});
  BoundServer collector_srv(&collector);

  grparse::CollectorTargets targets;
  targets.markup = collector_srv.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundServer parser_srv(&parser_service);

  auto stub = parsev1::ParseService::NewStub(
      grpc::CreateChannel(parser_srv.target(), grpc::InsecureChannelCredentials()));
  parsev1::ConvertSourceRequest req;
  auto* src = req.mutable_request()->add_sources()->mutable_file();
  src->set_filename("table.md");
  src->set_base64_string(grparse::encode_base64("x", 1));
  auto* options = req.mutable_request()->mutable_options();
  options->add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
  options->set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);

  parsev1::ConvertSourceResponse resp;
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
  const grpc::Status status = stub->ConvertSource(&ctx, req, &resp);
  require(status.ok(), "ConvertSource gRPC status: " + status.error_message());
  const auto& converted = resp.response();
  require(converted.status() == parsev1::CONVERSION_STATUS_SUCCESS && converted.errors_size() == 0,
          "ConvertSource conversion succeeded with STRUCTURE_VALIDATION_ENFORCE");
  require_equal(converted.document().doc().tables_size(), 2,
                "both Pages and Keynote tables round-tripped over gRPC");
  assert_iwa_table_contract(converted.document().doc().tables(0).data(), "grpc-pages-table");
  assert_iwa_table_contract(converted.document().doc().tables(1).data(), "grpc-keynote-table");
  require(converted.document().exports().md().find("4650") != std::string::npos &&
              converted.document().exports().md().find("2026-11-30 14:30:05") !=
                  std::string::npos &&
              converted.document().exports().md().find("True") != std::string::npos,
          "rendered markdown carries displayed cell strings");
}

}  // namespace

int main() {
  const auto pages = grparse::iwork::read_pages_tables(build_synthetic_pages_iwa_zip());
  require(pages.ok, "Pages IWA parse ok: " + pages.error);
  require_equal(static_cast<int>(pages.tables.size()), 1, "Pages IWA table count");
  assert_iwa_table_contract(pages.tables[0], "pages-iwa");

  const auto keynote = grparse::iwork::read_keynote_tables(build_synthetic_keynote_iwa_zip(false));
  require(keynote.ok, "Keynote IWA parse ok: " + keynote.error);
  require_equal(static_cast<int>(keynote.tables.size()), 1, "Keynote IWA table count");
  assert_iwa_table_contract(keynote.tables[0], "keynote-iwa");

  const auto keynote_nested =
      grparse::iwork::read_keynote_tables(build_synthetic_keynote_iwa_zip(true));
  require(keynote_nested.ok, "Keynote nested Index.zip parse ok: " + keynote_nested.error);
  require_equal(static_cast<int>(keynote_nested.tables.size()), 1,
                "Keynote nested Index.zip table count");
  assert_iwa_table_contract(keynote_nested.tables[0], "keynote-nested-iwa");

  test_legacy_xml_pages_and_keynote();
  test_cell_edge_cases();
  test_grpc_roundtrip_preserves_typed_cells(pages.tables[0], keynote.tables[0]);

  std::println("iwork-cell-values-test: ok");
  return 0;
}
