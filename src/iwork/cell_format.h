// Formatting and typed CellValue population for iWork numbers (IEEE 754-2008
// decimal128 and IEEE binary64), Apple-epoch dates (2001-01-01 00:00:00),
// durations, and checkbox/boolean cells.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::iwork {

struct DecodedDecimal128 {
  bool negative = false;
  // Unsigned base-10 digits without leading zeros ("0" when zero).
  std::string digits;
  // Value is (-1)^negative * int(digits) * 10^exponent.
  int exponent = 0;
  bool is_zero() const { return digits == "0"; }
  bool is_positive() const { return !negative && !is_zero(); }
};

// Decodes a 16-byte little-endian IEEE 754-2008 decimal128 in binary integer
// encoding. Rejects NaN and infinities (combination bits 0x78).
std::optional<DecodedDecimal128> decode_decimal128(std::string_view bytes);

// Populates TableCell.value.decimal and TableCell.text from a decoded
// decimal128.
void populate_decimal128_cell(const DecodedDecimal128& value,
                              ai::pipestream::document::v1::TableCell* out);

// Populates TableCell.value.number and TableCell.text from a finite IEEE
// binary64 double. Returns false on NaN or infinity.
bool populate_double_cell(double value,
                          ai::pipestream::document::v1::TableCell* out);

// Populates TableCell.value.datetime (CivilDateTime, no timezone offset) and
// TableCell.text ("YYYY-MM-DD HH:MM:SS") from seconds since 2001-01-01
// 00:00:00. Returns false when out of range [0001-01-01, 9999-12-31] or
// non-finite.
bool populate_apple_date_cell(double apple_seconds,
                              ai::pipestream::document::v1::TableCell* out);

// Populates TableCell.value.boolean and TableCell.text ("True" or "False").
void populate_apple_bool_cell(bool checked,
                              ai::pipestream::document::v1::TableCell* out);

// Renders an iWork duration (seconds) the way Docling formats timedelta,
// without setting TableCell.value. Returns nullopt when non-finite or out of
// timedelta range.
std::optional<std::string> format_apple_duration(double seconds);

// Drops U+FFFC object-replacement placeholders from cell text.
std::string strip_object_replacement(std::string_view text);

}  // namespace grparse::iwork
