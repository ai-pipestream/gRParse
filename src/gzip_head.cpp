#include "grparse/gzip_head.h"

#include <algorithm>
#include <cstdint>
#include <limits>

#include <miniz.h>

namespace grparse {
namespace {

constexpr uint8_t kMagic0 = 0x1F;
constexpr uint8_t kMagic1 = 0x8B;
constexpr uint8_t kMethodDeflate = 8;
constexpr uint8_t kFlagHeaderCrc = 0x02;
constexpr uint8_t kFlagExtra = 0x04;
constexpr uint8_t kFlagName = 0x08;
constexpr uint8_t kFlagComment = 0x10;
constexpr uint8_t kFlagsReserved = 0xE0;
constexpr size_t kFixedHeaderBytes = 10;
constexpr size_t kTrailerBytes = 8;

enum class Step { kDone, kTruncated, kCorrupt };

uint8_t at(std::string_view in, size_t pos) { return static_cast<uint8_t>(in[pos]); }

uint32_t le16(std::string_view in, size_t pos) {
  return at(in, pos) | (static_cast<uint32_t>(at(in, pos + 1)) << 8);
}

uint32_t le32(std::string_view in, size_t pos) { return le16(in, pos) | (le16(in, pos + 2) << 16); }

uint32_t crc32_of(std::string_view bytes) {
  return static_cast<uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()));
}

// Reads one member header at the start of `in` and sets *body to where its
// deflate data starts. The magic is checked as far as the window holds it,
// so a window that ends inside a header is truncated, not corrupt.
Step member_header(std::string_view in, size_t* body) {
  if (!in.empty() && at(in, 0) != kMagic0) return Step::kCorrupt;
  if (in.size() > 1 && at(in, 1) != kMagic1) return Step::kCorrupt;
  if (in.size() > 2 && at(in, 2) != kMethodDeflate) return Step::kCorrupt;
  if (in.size() > 3 && (at(in, 3) & kFlagsReserved) != 0) return Step::kCorrupt;
  if (in.size() < kFixedHeaderBytes) return Step::kTruncated;
  const uint8_t flags = at(in, 3);
  size_t pos = kFixedHeaderBytes;
  if ((flags & kFlagExtra) != 0) {
    if (in.size() < pos + 2) return Step::kTruncated;
    pos += 2 + le16(in, pos);
    if (in.size() < pos) return Step::kTruncated;
  }
  for (const uint8_t field : {kFlagName, kFlagComment}) {
    if ((flags & field) == 0) continue;
    const size_t end = in.find('\0', pos);
    if (end == std::string_view::npos) return Step::kTruncated;
    pos = end + 1;
  }
  if ((flags & kFlagHeaderCrc) != 0) {
    if (in.size() < pos + 2) return Step::kTruncated;
    if ((crc32_of(in.substr(0, pos)) & 0xFFFFu) != le16(in, pos)) return Step::kCorrupt;
    pos += 2;
  }
  *body = pos;
  return Step::kDone;
}

// Inflates the raw deflate data of one member into *out, up to max_output
// bytes in all, and sets *used to the compressed bytes it took. kDone means
// the deflate stream ended inside the window and the output.
Step inflate_member(std::string_view deflate, size_t max_output, std::string* out, size_t* used) {
  mz_stream stream{};
  if (mz_inflateInit2(&stream, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return Step::kCorrupt;
  const size_t start = out->size();
  out->resize(max_output);
  constexpr size_t kMaxChunk = std::numeric_limits<unsigned int>::max();
  stream.next_in = reinterpret_cast<const unsigned char*>(deflate.data());
  stream.avail_in = static_cast<unsigned int>(std::min(deflate.size(), kMaxChunk));
  stream.next_out = reinterpret_cast<unsigned char*>(out->data() + start);
  stream.avail_out = static_cast<unsigned int>(std::min(max_output - start, kMaxChunk));
  Step step = Step::kTruncated;
  while (stream.avail_out > 0) {
    const int status = mz_inflate(&stream, MZ_SYNC_FLUSH);
    if (status == MZ_STREAM_END) {
      step = Step::kDone;
      break;
    }
    // No progress without more input than the window holds, or output room.
    if (status == MZ_BUF_ERROR) break;
    if (status != MZ_OK) {
      step = Step::kCorrupt;
      break;
    }
  }
  out->resize(start + static_cast<size_t>(stream.total_out));
  *used = static_cast<size_t>(stream.total_in);
  mz_inflateEnd(&stream);
  return step;
}

}  // namespace

std::optional<std::string> gzip_head(std::string_view bytes, size_t max_output, size_t max_input) {
  if (bytes.size() < 2 || at(bytes, 0) != kMagic0 || at(bytes, 1) != kMagic1) {
    return std::nullopt;
  }
  std::string_view rest = bytes.substr(0, std::min(bytes.size(), max_input));
  std::string out;
  while (out.size() < max_output) {
    size_t body = 0;
    const Step header = member_header(rest, &body);
    if (header == Step::kCorrupt) return std::nullopt;
    if (header == Step::kTruncated) break;
    const size_t member_start = out.size();
    size_t used = 0;
    const Step member = inflate_member(rest.substr(body), max_output, &out, &used);
    if (member == Step::kCorrupt) return std::nullopt;
    if (member == Step::kTruncated) break;
    // The trailer: CRC-32 and size (mod 2^32) of this member's output.
    const size_t trailer = body + used;
    if (rest.size() < trailer + kTrailerBytes) break;
    const std::string_view produced = std::string_view(out).substr(member_start);
    if (le32(rest, trailer) != crc32_of(produced) ||
        le32(rest, trailer + 4) != static_cast<uint32_t>(produced.size())) {
      return std::nullopt;
    }
    rest = rest.substr(trailer + kTrailerBytes);
    // NUL padding may follow a member (tape blocking); anything else must
    // start the next member.
    const size_t next = rest.find_first_not_of('\0');
    if (next == std::string_view::npos) break;
    rest = rest.substr(next);
  }
  return out;
}

}  // namespace grparse
