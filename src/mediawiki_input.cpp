#include "grparse/mediawiki_input.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "grparse/content_sniff.h"
#include "grparse/gzip_head.h"

namespace grparse {
namespace {

// Docling's _HEAD_BYTES and _GZIP_PROBE_BYTES.
constexpr size_t kHeadBytes = 8192;
constexpr size_t kGzipProbeBytes = 64 * 1024;
constexpr size_t kTarBlockBytes = 512;
constexpr size_t kTarChecksumAt = 148;
constexpr size_t kTarChecksumBytes = 8;
constexpr std::string_view kExportNamespaces[] = {"http://www.mediawiki.org/xml/export-",
                                                  "https://www.mediawiki.org/xml/export-"};
constexpr std::string_view kXmlNamespace = "http://www.w3.org/XML/1998/namespace";
constexpr std::string_view kRootName = "mediawiki";

uint8_t byte_of(char c) { return static_cast<uint8_t>(c); }

std::string lowercase(std::string_view text) {
  std::string out(text);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// XML name characters as far as ASCII goes; every non-ASCII byte is taken
// as one, which is what a UTF-8 name character is made of.
bool is_name_start(char c) {
  return std::isalpha(byte_of(c)) != 0 || c == '_' || c == ':' || byte_of(c) >= 0x80;
}

bool is_name_char(char c) {
  return is_name_start(c) || std::isdigit(byte_of(c)) != 0 || c == '-' || c == '.';
}

// The head as text whose ASCII characters are themselves: a UTF-8 BOM is
// dropped, and UTF-16 behind its BOM is narrowed, each code unit above
// ASCII standing in as 0x80 (a name character, never markup).
std::string prolog_text(std::string_view head) {
  if (head.starts_with("\xEF\xBB\xBF")) return std::string(head.substr(3));
  const bool little = head.starts_with("\xFF\xFE");
  if (!little && !head.starts_with("\xFE\xFF")) return std::string(head);
  std::string out;
  for (size_t i = 2; i + 1 < head.size(); i += 2) {
    const uint32_t unit = little ? (byte_of(head[i]) | (byte_of(head[i + 1]) << 8))
                                 : ((byte_of(head[i]) << 8) | byte_of(head[i + 1]));
    out.push_back(unit < 0x80 ? static_cast<char>(unit) : '\x80');
  }
  return out;
}

// A recursive-descent read of the prolog and the root start tag, which is
// all of the document the probe needs.
class RootReader {
 public:
  explicit RootReader(std::string_view text) : text_(text) {}

  bool mediawiki_root() {
    if (at("<?xml") && pos_ + 5 < text_.size() &&
        (is_space(text_[pos_ + 5]) || text_[pos_ + 5] == '?')) {
      if (!skip_past("?>")) return false;
    }
    for (;;) {
      skip_space();
      if (pos_ >= text_.size() || text_[pos_] != '<') return false;
      if (at("<!--")) {
        if (!skip_comment()) return false;
      } else if (at("<?")) {
        if (!skip_instruction()) return false;
      } else if (at("<!DOCTYPE")) {
        return doctype_names_mediawiki();
      } else if (at("<!")) {
        return false;
      } else {
        ++pos_;
        return root_tag_is_mediawiki();
      }
    }
  }

 private:
  bool at(std::string_view token) const { return text_.substr(pos_).starts_with(token); }

  bool skip_space() {
    const size_t start = pos_;
    while (pos_ < text_.size() && is_space(text_[pos_])) ++pos_;
    return pos_ > start;
  }

  bool skip_past(std::string_view token) {
    const size_t end = text_.find(token, pos_);
    if (end == std::string_view::npos) return false;
    pos_ = end + token.size();
    return true;
  }

  std::string_view name() {
    const size_t start = pos_;
    if (pos_ >= text_.size() || !is_name_start(text_[pos_])) return {};
    while (pos_ < text_.size() && is_name_char(text_[pos_])) ++pos_;
    return text_.substr(start, pos_ - start);
  }

  // "--" may not appear inside a comment.
  bool skip_comment() {
    const size_t body = pos_ + 4;
    const size_t dashes = text_.find("--", body);
    if (dashes == std::string_view::npos || !text_.substr(dashes).starts_with("-->")) return false;
    pos_ = dashes + 3;
    return true;
  }

  // A declaration ("xml" in any case) after the start is malformed.
  bool skip_instruction() {
    pos_ += 2;
    const std::string_view target = name();
    if (target.empty() || lowercase(target) == "xml") return false;
    return skip_past("?>");
  }

  // expat reports a DOCTYPE once its name and external id are read, which
  // the head must hold up to the internal subset or the closing '>'.
  bool doctype_names_mediawiki() {
    pos_ += 9;
    if (!skip_space()) return false;
    const std::string_view doctype = name();
    return doctype == kRootName && text_.find_first_of("[>", pos_) != std::string_view::npos;
  }

  bool root_tag_is_mediawiki() {
    const std::string_view element = name();
    if (element.empty()) return false;
    std::optional<std::string_view> default_namespace;
    std::map<std::string_view, std::string_view> prefixes;
    std::set<std::string_view> attributes;
    for (;;) {
      const bool spaced = skip_space();
      if (pos_ >= text_.size()) return false;
      if (text_[pos_] == '>' || at("/>")) break;
      const std::string_view attribute = name();
      if (!spaced || attribute.empty() || !attributes.insert(attribute).second) return false;
      skip_space();
      if (pos_ >= text_.size() || text_[pos_] != '=') return false;
      ++pos_;
      skip_space();
      if (pos_ >= text_.size() || (text_[pos_] != '"' && text_[pos_] != '\'')) return false;
      const size_t close = text_.find(text_[pos_], pos_ + 1);
      if (close == std::string_view::npos) return false;
      const std::string_view value = text_.substr(pos_ + 1, close - pos_ - 1);
      if (value.contains('<')) return false;
      pos_ = close + 1;
      if (attribute == "xmlns") {
        default_namespace = value;
      } else if (attribute.starts_with("xmlns:")) {
        if (value.empty()) return false;  // a prefix cannot be unbound
        prefixes[attribute.substr(6)] = value;
      }
    }
    for (const std::string_view attribute : attributes) {
      if (attribute == "xmlns" || attribute.starts_with("xmlns:")) continue;
      if (!resolves(attribute, prefixes).has_value()) return false;
    }
    const auto element_namespace = resolves(element, prefixes);
    if (!element_namespace.has_value()) return false;
    const bool prefixed = element.contains(':');
    const std::string_view space =
        prefixed ? *element_namespace : default_namespace.value_or(std::string_view{});
    const std::string_view local = prefixed ? element.substr(element.find(':') + 1) : element;
    return local == kRootName &&
           (space.empty() || std::ranges::any_of(kExportNamespaces, [&](std::string_view ns) {
              return space.starts_with(ns);
            }));
  }

  // The namespace a qualified name's prefix is bound to ("" for none), or
  // nullopt when expat would refuse the name: an unbound prefix, an empty
  // prefix or local part, more than one colon, or the reserved xmlns prefix.
  static std::optional<std::string_view> resolves(
      std::string_view qualified, const std::map<std::string_view, std::string_view>& prefixes) {
    const size_t colon = qualified.find(':');
    if (colon == std::string_view::npos) return std::string_view{};
    const std::string_view prefix = qualified.substr(0, colon);
    const std::string_view local = qualified.substr(colon + 1);
    if (prefix.empty() || local.empty() || local.contains(':') || prefix == "xmlns") {
      return std::nullopt;
    }
    if (prefix == "xml") return kXmlNamespace;
    const auto bound = prefixes.find(prefix);
    if (bound == prefixes.end()) return std::nullopt;
    return bound->second;
  }

  std::string_view text_;
  size_t pos_ = 0;
};

// tarfile's nti over the checksum field: base-256 when the first byte says
// so, else octal text up to the first NUL, surrounded by whitespace.
std::optional<int64_t> tar_checksum(std::string_view field) {
  if (byte_of(field[0]) == 0x80 || byte_of(field[0]) == 0xFF) {
    int64_t value = 0;
    for (size_t i = 1; i < field.size(); ++i) value = value * 256 + byte_of(field[i]);
    if (byte_of(field[0]) == 0xFF) value -= int64_t{1} << (8 * (field.size() - 1));
    return value;
  }
  std::string_view text = field.substr(0, std::min(field.find('\0'), field.size()));
  const auto blank = [](char c) { return std::isspace(byte_of(c)) != 0; };
  while (!text.empty() && blank(text.front())) text.remove_prefix(1);
  while (!text.empty() && blank(text.back())) text.remove_suffix(1);
  int64_t sign = 1;
  if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
    sign = text.front() == '-' ? -1 : 1;
    text.remove_prefix(1);
    if (text.empty()) return std::nullopt;
  }
  int64_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '7') return std::nullopt;
    value = value * 8 + (c - '0');
  }
  return sign * value;
}

std::string_view gzip_payload_name(std::string_view name) {
  return lowercase(name).ends_with(".gz") ? name.substr(0, name.size() - 3) : name;
}

bool xml_or_unknown(std::string_view mimetype) {
  return mimetype.empty() || mimetype == "application/octet-stream" ||
         mimetype == "application/xml" || mimetype == "text/xml";
}

}  // namespace

bool is_wikitext_name(std::string_view filename) {
  const std::string name = lowercase(filename);
  return name.ends_with(".wiki") || name.ends_with(".wikitext");
}

bool is_mediawiki_xml(std::string_view head) {
  const std::string text = prolog_text(head);
  if (!text.contains('<')) return false;
  return RootReader(text).mediawiki_root();
}

bool is_tar_header(std::string_view head) {
  if (head.size() < kTarBlockBytes) return false;
  const std::string_view block = head.substr(0, kTarBlockBytes);
  if (std::ranges::all_of(block, [](char c) { return c == '\0'; })) return false;
  const auto stated = tar_checksum(block.substr(kTarChecksumAt, kTarChecksumBytes));
  if (!stated.has_value()) return false;
  // The checksum field itself counts as eight spaces, read unsigned and, as
  // some old tar writers did, signed.
  int64_t unsigned_sum = 8 * ' ';
  int64_t signed_sum = 8 * ' ';
  for (size_t i = 0; i < kTarBlockBytes; ++i) {
    if (i >= kTarChecksumAt && i < kTarChecksumAt + kTarChecksumBytes) continue;
    unsigned_sum += byte_of(block[i]);
    signed_sum += static_cast<int8_t>(byte_of(block[i]));
  }
  return *stated == unsigned_sum || *stated == signed_sum;
}

bool is_mediawiki_input(std::string_view mimetype, const std::filesystem::path& filename,
                        std::string_view bytes) {
  const std::string name = filename.filename().string();
  if (is_wikitext_name(name)) return true;
  if (mimetype == "application/gzip" || mimetype == "application/x-gzip") {
    const std::optional<std::string> head = gzip_head(bytes, kHeadBytes, kGzipProbeBytes);
    if (!head.has_value() || is_tar_header(*head)) return false;
    return is_mediawiki_xml(*head) || is_wikitext_name(gzip_payload_name(name));
  }
  // Docling reads the type from the name when the bytes carry no magic, as
  // XML has none, so a .xml name or none at all opens the probe even where
  // the text ladder here called the bytes text/plain.
  if (xml_or_unknown(mimetype) || xml_or_unknown(extension_mimetype(filename))) {
    return is_mediawiki_xml(bytes.substr(0, kHeadBytes));
  }
  return false;
}

}  // namespace grparse
