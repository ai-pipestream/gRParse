#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace grparse {

// The first decompressed bytes of a gzip stream (RFC 1952), for a format
// probe that must see inside the archive without unpacking it: at most
// max_output bytes, inflated from at most max_input bytes of the input. A
// member that ends inside the window is checked against its CRC-32 and
// size, and the members that follow it (NUL padding between them skipped)
// continue the output, as zlib reads a multi-member file. nullopt when the
// bytes are not gzip or what the window holds is corrupt: a bad header,
// reserved flag bits, a bad header CRC, a bad deflate stream, a trailer
// that does not match, or a non-NUL byte after a member that does not
// start another. A stream that is merely cut short by the window is not
// corrupt; its output so far is returned.
std::optional<std::string> gzip_head(std::string_view bytes, size_t max_output, size_t max_input);

}  // namespace grparse
