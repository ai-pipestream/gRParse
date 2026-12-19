// Reads the reference fixtures of the geometric form keying
// (tests/form_keying/reference/README.md): page inputs as the C++ port
// takes them, and small accessors over the JSON the reference results are in.
// Test-only.
#ifndef GRPARSE_TESTS_FORM_KEYING_FIXTURE_H
#define GRPARSE_TESTS_FORM_KEYING_FIXTURE_H

#include <cstdint>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "../../src/form_keying/types.h"
#include "grparse/json_reader.h"
#include "miniz.h"

namespace form_keying_fixture {

namespace fk = grparse::form_keying;
using Json = grparse::json::Value;

inline const Json& at(const Json& object, std::string_view name) {
  const Json* found = object.find(name);
  if (found == nullptr) throw std::runtime_error("fixture: no member " + std::string(name));
  return *found;
}

inline bool is_null(const Json& value) { return value.kind == Json::Kind::kNull; }

inline double number(const Json& value) {
  if (value.kind == Json::Kind::kInteger) return static_cast<double>(value.integer);
  if (value.kind == Json::Kind::kNumber) return value.number;
  throw std::runtime_error("fixture: expected a number");
}

inline int integer(const Json& value) {
  if (value.kind != Json::Kind::kInteger) throw std::runtime_error("fixture: expected an integer");
  return static_cast<int>(value.integer);
}

inline fk::Box box(const Json& value) {
  return {number(value.elements.at(0)), number(value.elements.at(1)),
          number(value.elements.at(2)), number(value.elements.at(3))};
}

inline fk::Label label(std::string_view name) {
  if (name == "form") return fk::Label::kForm;
  if (name == "key_value_region") return fk::Label::kKeyValueRegion;
  if (name == "table") return fk::Label::kTable;
  if (name == "document_index") return fk::Label::kDocumentIndex;
  if (name == "picture") return fk::Label::kPicture;
  if (name == "checkbox_selected") return fk::Label::kCheckboxSelected;
  if (name == "checkbox_unselected") return fk::Label::kCheckboxUnselected;
  if (name == "section_header") return fk::Label::kSectionHeader;
  if (name == "page_header") return fk::Label::kPageHeader;
  if (name == "page_footer") return fk::Label::kPageFooter;
  if (name == "title") return fk::Label::kTitle;
  if (name == "footnote") return fk::Label::kFootnote;
  if (name == "text") return fk::Label::kText;
  if (name == "list_item") return fk::Label::kListItem;
  if (name == "caption") return fk::Label::kCaption;
  if (name == "code") return fk::Label::kCode;
  if (name == "formula") return fk::Label::kFormula;
  return fk::Label::kOther;
}

// One page as assign() takes it.
struct Page {
  std::string name;
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;
  fk::TableCells tables;
  std::vector<fk::Box> rules;
};

inline std::string text_or_empty(const Json& object, std::string_view name) {
  const Json* found = object.find(name);
  return found == nullptr || is_null(*found) ? std::string() : found->string;
}

inline Page page(const Json& input) {
  Page read;
  if (const Json* name = input.find("name")) read.name = name->string;
  for (const Json& w : at(input, "widgets").elements) {
    fk::Widget widget;
    widget.box = box(at(w, "box"));
    widget.text = text_or_empty(w, "text");
    widget.field_name = text_or_empty(w, "name");
    widget.button = text_or_empty(w, "type") == "/Btn";
    widget.flags = static_cast<uint32_t>(integer(at(w, "flags")));
    read.widgets.push_back(std::move(widget));
  }
  for (const Json& r : at(input, "regions").elements) {
    fk::Region region;
    region.id = integer(at(r, "id"));
    region.label = label(at(r, "label").string);
    region.box = box(at(r, "box"));
    if (const Json* parent = r.find("parent"); parent != nullptr && !is_null(*parent)) {
      region.parent = integer(*parent);
    }
    for (const Json& c : at(r, "cells").elements) {
      region.cells.push_back({integer(at(c, "index")), at(c, "text").string, box(at(c, "box"))});
    }
    read.regions.push_back(std::move(region));
  }
  for (const Json& t : at(input, "tables").elements) {
    std::vector<fk::TableCell>& cells = read.tables[integer(at(t, "id"))];
    for (const Json& c : at(t, "cells").elements) {
      fk::TableCell cell;
      if (!is_null(at(c, "box"))) cell.box = box(at(c, "box"));
      cell.start_row = integer(at(c, "rows").elements.at(0));
      cell.end_row = integer(at(c, "rows").elements.at(1));
      cell.start_col = integer(at(c, "cols").elements.at(0));
      cell.end_col = integer(at(c, "cols").elements.at(1));
      cell.text = at(c, "text").string;
      cells.push_back(std::move(cell));
    }
  }
  if (const Json* rules = input.find("rules")) {
    for (const Json& r : rules->elements) read.rules.push_back(box(r));
  }
  return read;
}

// The bytes inside a gzip file (RFC 1952, one member), checked against its
// CRC-32 and length trailer.
inline std::string gunzip(const std::string& file, const std::string& path) {
  const auto fail = [&path](const char* why) {
    return std::runtime_error("fixture: " + path + ": " + why);
  };
  const auto byte = [&file](size_t at) { return static_cast<uint8_t>(file[at]); };
  if (file.size() < 18 || byte(0) != 0x1f || byte(1) != 0x8b || byte(2) != 8) {
    throw fail("not a gzip file");
  }
  const uint8_t flags = byte(3);
  size_t at = 10;
  if (flags & 0x04) at += 2 + (byte(at) | byte(at + 1) << 8);  // FEXTRA
  for (const uint8_t zero_terminated : {0x08, 0x10}) {         // FNAME, FCOMMENT
    if (flags & zero_terminated) at = file.find('\0', at) + 1;
  }
  if (flags & 0x02) at += 2;  // FHCRC
  if (at == 0 || at + 8 > file.size()) throw fail("gzip header runs past the file");
  size_t size = 0;
  void* inflated = tinfl_decompress_mem_to_heap(file.data() + at, file.size() - at - 8, &size, 0);
  if (inflated == nullptr) throw fail("gzip data does not inflate");
  std::string text(static_cast<const char*>(inflated), size);
  mz_free(inflated);
  const auto trailer = [&](size_t from) {
    return static_cast<uint32_t>(byte(from)) | static_cast<uint32_t>(byte(from + 1)) << 8 |
           static_cast<uint32_t>(byte(from + 2)) << 16 | static_cast<uint32_t>(byte(from + 3)) << 24;
  };
  const auto crc = static_cast<uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(text.data()), text.size()));
  if (crc != trailer(file.size() - 8) || static_cast<uint32_t>(text.size()) != trailer(file.size() - 4)) {
    throw fail("gzip checksum or length does not match");
  }
  return text;
}

// The parsed fixture file (JSON, or gzip of it when the name ends in .gz);
// throws when it is missing, damaged or not JSON.
inline Json load(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("fixture: cannot open " + path);
  std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (path.ends_with(".gz")) text = gunzip(text, path);
  grparse::json::Limits limits;
  limits.max_values = 200'000'000;
  grparse::json::Parsed parsed = grparse::json::parse(text, limits);
  if (!parsed.ok) throw std::runtime_error("fixture: " + path + ": " + parsed.error);
  return std::move(parsed.value);
}

}  // namespace form_keying_fixture

#endif
