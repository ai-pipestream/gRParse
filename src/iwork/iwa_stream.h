// Low-level ZIP, gzip, raw-Snappy IWA chunk, and protobuf wire helpers for
// iWork containers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "grparse/iwork_tables.h"

namespace grparse::iwork {

struct ZipMemberInfo {
  uint32_t index = 0;
  std::string name;
  uint64_t uncomp_size = 0;
  uint16_t method = 0;
  uint16_t bit_flag = 0;
};

class ZipContainer {
 public:
  ZipContainer() = default;
  ~ZipContainer();
  ZipContainer(const ZipContainer&) = delete;
  ZipContainer& operator=(const ZipContainer&) = delete;

  bool open(std::string_view bytes, const ArchiveLimits& limits, std::string_view kind,
            std::string* error);

  const std::vector<ZipMemberInfo>& members() const { return members_; }
  const ZipMemberInfo* find(std::string_view name) const;
  bool read_member(const ZipMemberInfo& info, size_t max_bytes, std::string* out,
                   std::string* error);

 private:
  struct Impl;
  Impl* impl_ = nullptr;
  std::vector<ZipMemberInfo> members_;
};

// Decompresses a gzip stream against `max_bytes`, checking header, trailer
// CRC-32, and ISIZE.
bool gunzip_bounded(std::string_view compressed, size_t max_bytes, std::string* out,
                    std::string* error);

// Decompresses one .iwa member (concatenated 4-byte chunk headers + raw Snappy
// blocks) bounded by `budget_bytes`.
bool decompress_iwa_member(std::string_view data, size_t budget_bytes, std::string* out,
                           std::string* error);

struct WireValue {
  bool is_bytes = false;
  uint64_t varint = 0;
  std::string bytes;
};

using FieldMap = std::map<uint32_t, std::vector<WireValue>>;

struct IwaObject {
  uint64_t identifier = 0;
  uint32_t message_type = 0;
  std::string payload;
};

bool read_varint(std::string_view buf, size_t* pos, uint64_t* out);
bool read_wire_fields(std::string_view buf, FieldMap* out);
FieldMap safe_wire_fields(std::string_view buf);

std::optional<uint64_t> first_varint(const FieldMap& fields, uint32_t field_no);
const std::string* first_bytes(const FieldMap& fields, uint32_t field_no);
std::optional<uint64_t> read_tsp_reference(std::string_view buf);
std::optional<uint64_t> reference_field(const FieldMap& fields, uint32_t field_no);
std::vector<uint64_t> reference_list(const FieldMap& fields, uint32_t field_no);

// Parses every archived object from the `.iwa` members in `zip`.
bool read_iwa_objects(ZipContainer* zip, const ArchiveLimits& limits, std::string_view kind,
                      std::map<uint64_t, IwaObject>* objects, std::string* error);

}  // namespace grparse::iwork
