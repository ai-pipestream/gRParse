// Typed table and cell extraction for Apple Pages (.pages) and Keynote (.key)
// containers across both container generations:
//   - iWork 2013+ IWA object graphs (Index/*.iwa and Keynote nested Index.zip)
//   - iWork '09 XML trees (index.xml[.gz] for Pages, index.apxl[.gz] for Keynote)
//
// Every parsed cell sets TableCell.text to its rendered display string and, when
// the source stores a number, date, or checkbox/boolean cell, populates
// TableCell.value (CellValue: decimal or number, datetime, boolean). Text,
// duration, empty, and unknown cell kinds leave TableCell.value unset rather
// than forcing an untyped or unsupported kind into one of those three arms.
//
// Pages and Keynote do not yet have a full-document collector route in
// collector_coordinator (#278, #517); this module defines and pins the typed
// table-cell contract over real container bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::iwork {

inline constexpr size_t kDefaultMaxMemberCount = 4096;
inline constexpr size_t kDefaultMaxFileBytes = 64u * 1024u * 1024u;
inline constexpr size_t kDefaultMaxTotalBytes = 256u * 1024u * 1024u;

struct ArchiveLimits {
  size_t max_member_count = kDefaultMaxMemberCount;
  size_t max_file_bytes = kDefaultMaxFileBytes;
  size_t max_total_bytes = kDefaultMaxTotalBytes;
};

// Shared string and rich-text tables of one TST.TableModelArchive, keyed by the
// 32-bit entry key packed cells reference.
struct SharedStrings {
  std::map<uint32_t, std::string> strings;
  std::map<uint32_t, std::string> rich_text;
};

struct ReadResult {
  bool ok = false;
  std::string error;
  std::vector<ai::pipestream::document::v1::TableData> tables;
};

// Decodes one packed TST tile-row cell (version 4 legacy or version 5 current)
// starting at `start` inside `row_storage`. Populates `out->text` and, for
// number/currency, date, and checkbox/boolean cells, `out->value`. Returns
// false when `start` does not hold a non-empty supported cell, leaving `out`
// clear.
bool populate_iwa_table_cell(std::string_view row_storage, size_t start,
                             const SharedStrings& shared,
                             ai::pipestream::document::v1::TableCell* out);

// Reads every body/floating table from a Pages (.pages) ZIP container in
// document order (2013+ Index/*.iwa or '09 index.xml[.gz]).
ReadResult read_pages_tables(std::string_view archive_bytes,
                             const ArchiveLimits& limits = {});

// Reads every slide table from a Keynote (.key) ZIP container in slide and
// reading order (2013+ Index/*.iwa, Keynote 2018+ nested Index.zip, or '09
// index.apxl[.gz]; master slides are skipped).
ReadResult read_keynote_tables(std::string_view archive_bytes,
                               const ArchiveLimits& limits = {});

}  // namespace grparse::iwork
