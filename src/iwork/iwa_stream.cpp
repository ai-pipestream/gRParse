#include "iwa_stream.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <miniz.h>

namespace grparse::iwork {
namespace {

constexpr size_t kMaxStreamBytes = 256u * 1024u * 1024u;
constexpr uint8_t kSnappyChunkTag = 0x00;
constexpr uint16_t kZipMethodStored = 0;
constexpr uint16_t kZipMethodDeflated = 8;

uint32_t le32(std::string_view buf, size_t at) {
  return static_cast<uint8_t>(buf[at]) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(buf[at + 3])) << 24);
}

bool decompress_snappy_block(std::string_view block, size_t limit, std::string* out,
                             std::string* error) {
  size_t pos = 0;
  uint64_t expected = 0;
  if (!read_varint(block, &pos, &expected)) {
    *error = "truncated varint in Snappy block";
    return false;
  }
  if (expected > limit) {
    *error = "Snappy block exceeds decompression budget";
    return false;
  }
  std::string decoded;
  decoded.reserve(std::min<size_t>(static_cast<size_t>(expected), 65536u));

  while (pos < block.size()) {
    const auto tag = static_cast<uint8_t>(block[pos++]);
    const uint8_t kind = tag & 0x03u;
    if (kind == 0) {
      uint64_t len = tag >> 2;
      if (len >= 60) {
        const size_t extra = static_cast<size_t>(len - 59);
        if (pos + extra > block.size()) {
          *error = "truncated Snappy literal length";
          return false;
        }
        len = 0;
        for (size_t i = 0; i < extra; ++i) {
          len |= static_cast<uint64_t>(static_cast<uint8_t>(block[pos + i])) << (8 * i);
        }
        pos += extra;
      }
      ++len;
      if (len > block.size() - pos || decoded.size() + len > expected) {
        *error = "Snappy literal exceeds declared block length";
        return false;
      }
      decoded.append(block.data() + pos, static_cast<size_t>(len));
      pos += static_cast<size_t>(len);
      continue;
    }

    size_t length = 0;
    size_t offset = 0;
    if (kind == 1) {
      if (pos >= block.size()) {
        *error = "truncated Snappy 1-byte copy offset";
        return false;
      }
      length = 4u + ((tag >> 2) & 0x07u);
      offset = (static_cast<size_t>(tag >> 5) << 8) | static_cast<uint8_t>(block[pos++]);
    } else {
      const size_t width = (kind == 2) ? 2u : 4u;
      if (pos + width > block.size()) {
        *error = "truncated Snappy copy offset";
        return false;
      }
      length = static_cast<size_t>(tag >> 2) + 1u;
      for (size_t i = 0; i < width; ++i) {
        offset |= static_cast<size_t>(static_cast<uint8_t>(block[pos + i])) << (8 * i);
      }
      pos += width;
    }
    if (offset == 0 || offset > decoded.size() || decoded.size() + length > expected) {
      *error = "Snappy copy out of window or declared block length";
      return false;
    }
    const size_t start = decoded.size() - offset;
    if (offset >= length) {
      decoded.append(decoded, start, length);
    } else {
      for (size_t i = 0; i < length; ++i) decoded.push_back(decoded[start + i]);
    }
  }
  if (decoded.size() != expected) {
    *error = "Snappy block decoded size did not match header";
    return false;
  }
  *out += decoded;
  return true;
}

bool parse_stream_objects(std::string_view stream, std::map<uint64_t, IwaObject>* objects,
                          std::string* error) {
  size_t pos = 0;
  while (pos < stream.size()) {
    uint64_t info_len = 0;
    if (!read_varint(stream, &pos, &info_len) || info_len > stream.size() - pos) {
      *error = "truncated TSP.ArchiveInfo in IWA stream";
      return false;
    }
    FieldMap info;
    if (!read_wire_fields(stream.substr(pos, static_cast<size_t>(info_len)), &info)) {
      *error = "malformed TSP.ArchiveInfo in IWA stream";
      return false;
    }
    pos += static_cast<size_t>(info_len);

    const uint64_t identifier = first_varint(info, 1).value_or(0);
    auto found = info.find(2);
    if (found == info.end()) continue;
    for (const WireValue& msg_val : found->second) {
      if (!msg_val.is_bytes) continue;
      FieldMap msg;
      if (!read_wire_fields(msg_val.bytes, &msg)) {
        *error = "malformed MessageInfo in IWA stream";
        return false;
      }
      const uint64_t msg_type = first_varint(msg, 1).value_or(0);
      const uint64_t payload_len = first_varint(msg, 3).value_or(0);
      if (payload_len > stream.size() - pos) {
        *error = "truncated object payload in IWA stream";
        return false;
      }
      IwaObject obj;
      obj.identifier = identifier;
      obj.message_type = static_cast<uint32_t>(msg_type);
      obj.payload.assign(stream.data() + pos, static_cast<size_t>(payload_len));
      (*objects)[identifier] = std::move(obj);
      pos += static_cast<size_t>(payload_len);
    }
  }
  return true;
}

}  // namespace

struct ZipContainer::Impl {
  mz_zip_archive archive{};
  bool initialized = false;
  ~Impl() {
    if (initialized) mz_zip_reader_end(&archive);
  }
};

ZipContainer::~ZipContainer() { delete impl_; }

bool ZipContainer::open(std::string_view bytes, const ArchiveLimits& limits, std::string_view kind,
                        std::string* error) {
  delete impl_;
  impl_ = new Impl();
  members_.clear();
  if (!mz_zip_reader_init_mem(&impl_->archive, bytes.data(), bytes.size(), 0)) {
    *error = std::string("could not open ") + std::string(kind) + " ZIP container";
    return false;
  }
  impl_->initialized = true;
  const mz_uint count = mz_zip_reader_get_num_files(&impl_->archive);
  if (count > limits.max_member_count) {
    *error = std::string(kind) + " archive exceeds max_member_count";
    return false;
  }
  uint64_t total_uncompressed = 0;
  members_.reserve(count);
  for (mz_uint i = 0; i < count; ++i) {
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&impl_->archive, i, &st)) {
      *error = std::string(kind) + " archive has unreadable central directory entry";
      return false;
    }
    if ((st.m_bit_flag & 0x1u) != 0 ||
        (st.m_method != kZipMethodStored && st.m_method != kZipMethodDeflated)) {
      *error = std::string(kind) + " document is encrypted or uses an unsupported ZIP method";
      return false;
    }
    if (st.m_uncomp_size > limits.max_total_bytes ||
        total_uncompressed > limits.max_total_bytes - st.m_uncomp_size) {
      *error = std::string(kind) + " archive exceeds max_total_bytes";
      return false;
    }
    total_uncompressed += st.m_uncomp_size;
    members_.push_back({i, st.m_filename, st.m_uncomp_size, st.m_method, st.m_bit_flag});
  }
  return true;
}

const ZipMemberInfo* ZipContainer::find(std::string_view name) const {
  for (const ZipMemberInfo& info : members_) {
    if (info.name == name) return &info;
  }
  return nullptr;
}

bool ZipContainer::read_member(const ZipMemberInfo& info, size_t max_bytes, std::string* out,
                               std::string* error) {
  if (info.uncomp_size > max_bytes) {
    *error = "archive member '" + info.name + "' exceeds max_file_bytes";
    return false;
  }
  out->resize(static_cast<size_t>(info.uncomp_size));
  if (info.uncomp_size == 0) return true;
  if (!mz_zip_reader_extract_to_mem(&impl_->archive, info.index, out->data(), out->size(), 0)) {
    *error = "failed to decompress archive member '" + info.name + "'";
    return false;
  }
  return true;
}

bool gunzip_bounded(std::string_view compressed, size_t max_bytes, std::string* out,
                    std::string* error) {
  if (compressed.size() < 18 || static_cast<uint8_t>(compressed[0]) != 0x1fu ||
      static_cast<uint8_t>(compressed[1]) != 0x8bu ||
      static_cast<uint8_t>(compressed[2]) != 0x08u) {
    *error = "invalid gzip header";
    return false;
  }
  const auto flags = static_cast<uint8_t>(compressed[3]);
  size_t pos = 10;
  const size_t body_limit = compressed.size() - 8;
  if ((flags & 0x04u) != 0) {
    if (pos + 2 > body_limit) return (*error = "truncated gzip FEXTRA", false);
    const size_t xlen = static_cast<uint8_t>(compressed[pos]) |
                        (static_cast<size_t>(static_cast<uint8_t>(compressed[pos + 1])) << 8);
    pos += 2;
    if (pos + xlen > body_limit) return (*error = "truncated gzip FEXTRA data", false);
    pos += xlen;
  }
  for (uint8_t str_flag : {uint8_t{0x08u}, uint8_t{0x10u}}) {
    if ((flags & str_flag) != 0) {
      const size_t nul = compressed.find('\0', pos);
      if (nul == std::string_view::npos || nul >= body_limit) {
        *error = "truncated gzip header string";
        return false;
      }
      pos = nul + 1;
    }
  }
  if ((flags & 0x02u) != 0) {
    if (pos + 2 > body_limit) return (*error = "truncated gzip FHCRC", false);
    pos += 2;
  }

  tinfl_decompressor decomp;
  tinfl_init(&decomp);
  std::vector<uint8_t> dict(TINFL_LZ_DICT_SIZE);
  size_t dict_ofs = 0;
  size_t in_pos = pos;
  out->clear();

  while (true) {
    size_t in_bytes = body_limit - in_pos;
    size_t out_bytes = dict.size() - dict_ofs;
    const uint32_t tinfl_flags = (in_pos + in_bytes < body_limit) ? TINFL_FLAG_HAS_MORE_INPUT : 0;
    const tinfl_status status = tinfl_decompress(
        &decomp, reinterpret_cast<const mz_uint8*>(compressed.data() + in_pos), &in_bytes,
        dict.data(), dict.data() + dict_ofs, &out_bytes, tinfl_flags);
    in_pos += in_bytes;
    if (out_bytes > 0) {
      if (out->size() + out_bytes > max_bytes) {
        *error = "gzip member expands past max_total_bytes";
        return false;
      }
      out->append(reinterpret_cast<const char*>(dict.data() + dict_ofs), out_bytes);
      dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
    }
    if (status == TINFL_STATUS_DONE) break;
    if (status < 0 || (in_bytes == 0 && out_bytes == 0)) {
      *error = "corrupt gzip deflate stream";
      return false;
    }
  }

  const uint32_t expected_crc = le32(compressed, body_limit);
  const uint32_t expected_isize = le32(compressed, body_limit + 4);
  const uint32_t actual_crc = static_cast<uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(out->data()), out->size()));
  if (actual_crc != expected_crc || (static_cast<uint32_t>(out->size()) != expected_isize)) {
    *error = "gzip CRC or length mismatch";
    return false;
  }
  return true;
}

bool decompress_iwa_member(std::string_view data, size_t budget_bytes, std::string* out,
                           std::string* error) {
  out->clear();
  const size_t ceiling = std::min(budget_bytes, kMaxStreamBytes);
  size_t pos = 0;
  while (pos < data.size()) {
    if (pos + 4 > data.size()) {
      *error = "truncated IWA chunk header";
      return false;
    }
    const auto tag = static_cast<uint8_t>(data[pos]);
    const size_t chunk_len = static_cast<uint8_t>(data[pos + 1]) |
                             (static_cast<size_t>(static_cast<uint8_t>(data[pos + 2])) << 8) |
                             (static_cast<size_t>(static_cast<uint8_t>(data[pos + 3])) << 16);
    pos += 4;
    if (tag != kSnappyChunkTag) {
      *error = "unsupported IWA compression tag";
      return false;
    }
    if (chunk_len > data.size() - pos) {
      *error = "truncated IWA chunk payload";
      return false;
    }
    if (!decompress_snappy_block(data.substr(pos, chunk_len), ceiling - out->size(), out, error)) {
      return false;
    }
    pos += chunk_len;
  }
  return true;
}

bool read_varint(std::string_view buf, size_t* pos, uint64_t* out) {
  uint64_t result = 0;
  unsigned shift = 0;
  while (true) {
    if (*pos >= buf.size() || shift > 63) return false;
    const auto byte = static_cast<uint8_t>(buf[(*pos)++]);
    result |= static_cast<uint64_t>(byte & 0x7fu) << shift;
    if ((byte & 0x80u) == 0) {
      *out = result;
      return true;
    }
    shift += 7;
  }
}

bool read_wire_fields(std::string_view buf, FieldMap* out) {
  out->clear();
  size_t pos = 0;
  while (pos < buf.size()) {
    uint64_t key = 0;
    if (!read_varint(buf, &pos, &key)) return false;
    const auto field_no = static_cast<uint32_t>(key >> 3);
    const auto wire_type = static_cast<uint32_t>(key & 0x07u);
    if (field_no == 0) return false;
    WireValue val;
    if (wire_type == 0) {
      if (!read_varint(buf, &pos, &val.varint)) return false;
    } else if (wire_type == 2) {
      uint64_t len = 0;
      if (!read_varint(buf, &pos, &len) || len > buf.size() - pos) return false;
      val.is_bytes = true;
      val.bytes.assign(buf.data() + pos, static_cast<size_t>(len));
      pos += static_cast<size_t>(len);
    } else if (wire_type == 1) {
      if (8 > buf.size() - pos) return false;
      val.is_bytes = true;
      val.bytes.assign(buf.data() + pos, 8);
      pos += 8;
    } else if (wire_type == 5) {
      if (4 > buf.size() - pos) return false;
      val.is_bytes = true;
      val.bytes.assign(buf.data() + pos, 4);
      pos += 4;
    } else {
      return false;
    }
    (*out)[field_no].push_back(std::move(val));
  }
  return true;
}

FieldMap safe_wire_fields(std::string_view buf) {
  FieldMap fields;
  if (!read_wire_fields(buf, &fields)) fields.clear();
  return fields;
}

std::optional<uint64_t> first_varint(const FieldMap& fields, uint32_t field_no) {
  auto found = fields.find(field_no);
  if (found == fields.end() || found->second.empty() || found->second[0].is_bytes) {
    return std::nullopt;
  }
  return found->second[0].varint;
}

const std::string* first_bytes(const FieldMap& fields, uint32_t field_no) {
  auto found = fields.find(field_no);
  if (found == fields.end() || found->second.empty() || !found->second[0].is_bytes) return nullptr;
  return &found->second[0].bytes;
}

std::optional<uint64_t> read_tsp_reference(std::string_view buf) {
  FieldMap fields;
  if (!read_wire_fields(buf, &fields)) return std::nullopt;
  return first_varint(fields, 1);
}

std::optional<uint64_t> reference_field(const FieldMap& fields, uint32_t field_no) {
  const std::string* raw = first_bytes(fields, field_no);
  if (raw == nullptr) return std::nullopt;
  return read_tsp_reference(*raw);
}

std::vector<uint64_t> reference_list(const FieldMap& fields, uint32_t field_no) {
  std::vector<uint64_t> ids;
  auto found = fields.find(field_no);
  if (found == fields.end()) return ids;
  for (const WireValue& val : found->second) {
    if (!val.is_bytes) continue;
    if (auto target = read_tsp_reference(val.bytes); target.has_value()) ids.push_back(*target);
  }
  return ids;
}

bool read_iwa_objects(ZipContainer* zip, const ArchiveLimits& limits, std::string_view kind,
                      std::map<uint64_t, IwaObject>* objects, std::string* error) {
  objects->clear();
  size_t remaining = limits.max_total_bytes;
  std::string member_bytes;
  std::string stream;
  for (const ZipMemberInfo& info : zip->members()) {
    if (!info.name.ends_with(".iwa")) continue;
    if (!zip->read_member(info, limits.max_file_bytes, &member_bytes, error)) return false;
    if (!decompress_iwa_member(member_bytes, remaining, &stream, error)) {
      *error = std::string(kind) + " member '" + info.name + "': " + *error;
      return false;
    }
    remaining -= stream.size();
    if (!parse_stream_objects(stream, objects, error)) return false;
  }
  return true;
}

}  // namespace grparse::iwork
