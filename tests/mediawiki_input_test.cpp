// The MediaWiki input probe (src/mediawiki_input.cpp) and the gzip head it
// opens (src/gzip_head.cpp), against Docling v2.157.0's decisions
// (docling/utils/mediawiki_input.py): wikitext by name, an export by its
// root element, bare or gzipped, never a tarball, never a corrupt gzip.
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include <miniz.h>

#include "grparse/gzip_head.h"
#include "grparse/mediawiki_input.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;

constexpr std::string_view kExport =
    "<mediawiki xmlns=\"http://www.mediawiki.org/xml/export-0.11/\" version=\"0.11\" "
    "xml:lang=\"en\">\n  <page>\n    <title>Golden</title>\n    <revision><text>"
    "'''Golden''' corpus page.</text></revision>\n  </page>\n</mediawiki>\n";

std::string le32(uint32_t value) {
  std::string out;
  for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<char>(value >> shift));
  return out;
}

uint32_t crc32_of(std::string_view bytes) {
  return static_cast<uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()));
}

std::string raw_deflate(std::string_view payload) {
  size_t size = 0;
  const int flags = static_cast<int>(tdefl_create_comp_flags_from_zip_params(
      MZ_DEFAULT_LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY));
  void* packed = tdefl_compress_mem_to_heap(payload.data(), payload.size(), &size, flags);
  require(packed != nullptr, "miniz compresses the test payload");
  std::string out(static_cast<const char*>(packed), size);
  mz_free(packed);
  return out;
}

// One gzip member: the fixed header (with `flags` and the optional fields
// `extra` names), the deflate data, then CRC-32 and size.
std::string gzip_member(std::string_view payload, uint8_t flags = 0, std::string_view extra = {}) {
  std::string out =
      std::string("\x1F\x8B\x08", 3) + static_cast<char>(flags) + std::string("\0\0\0\0\0\x03", 6);
  out += extra;
  return out + raw_deflate(payload) + le32(crc32_of(payload)) +
         le32(static_cast<uint32_t>(payload.size()));
}

// A ustar header block for one member named `name`, checksum filled in.
std::string tar_block(std::string_view name) {
  std::string block(512, '\0');
  block.replace(0, name.size(), name);
  block.replace(100, 8, "0000644", 8);
  block.replace(124, 12, "00000000012", 12);
  block.replace(148, 8, "        ");
  block[156] = '0';
  block.replace(257, 6, "ustar", 6);
  uint32_t sum = 0;
  for (const char c : block) sum += static_cast<uint8_t>(c);
  block.replace(148, 7, std::format("{:06o}", sum) + '\0');
  return block;
}

void verify_wikitext_names() {
  require(grparse::is_wikitext_name("Page.WIKI"), ".wiki in any case");
  require(grparse::is_wikitext_name("dir/notes.wikitext"), ".wikitext");
  require(!grparse::is_wikitext_name("page.wiki.txt"), "a later extension wins");
  require(!grparse::is_wikitext_name("page.wiki.gz"), "a gzip is probed, not named");
  require(!grparse::is_wikitext_name("wiki"), "a bare word is not an extension");
}

void verify_export_roots() {
  require(grparse::is_mediawiki_xml(kExport), "the export namespace");
  require(
      grparse::is_mediawiki_xml("<mediawiki xmlns=\"https://www.mediawiki.org/xml/export-0.10/\">"),
      "the https spelling of the namespace");
  require(grparse::is_mediawiki_xml("<mediawiki/>"), "no namespace at all");
  require(grparse::is_mediawiki_xml("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!-- dump -->\n"
                                    "<?xml-stylesheet href=\"x\"?>\n" +
                                    std::string(kExport)),
          "a declaration, a comment and an instruction before the root");
  require(grparse::is_mediawiki_xml("\xEF\xBB\xBF<?xml version=\"1.0\"?><mediawiki>"),
          "a UTF-8 BOM");
  std::string utf16 = "\xFF\xFE";
  for (const char c : std::string_view("<mediawiki xml:lang=\"\xC3\">")) {
    utf16 += c;
    utf16 += '\0';
  }
  require(grparse::is_mediawiki_xml(utf16), "UTF-16 behind its BOM");
  require(grparse::is_mediawiki_xml(
              "<mw:mediawiki xmlns:mw=\"http://www.mediawiki.org/xml/export-0.10/\">"),
          "a prefix the root binds to the export namespace");
  require(grparse::is_mediawiki_xml("<!DOCTYPE mediawiki SYSTEM \"export.dtd\">\n<x/>"),
          "a DOCTYPE that names mediawiki decides before the root");
}

void verify_other_xml_is_not_an_export() {
  require(!grparse::is_mediawiki_xml("<article xmlns=\"http://jats.nlm.nih.gov\">"),
          "another root");
  require(!grparse::is_mediawiki_xml("<mediawikis>"), "a longer name");
  require(!grparse::is_mediawiki_xml("<mediawiki xmlns=\"http://example.com/\">"),
          "another namespace");
  require(!grparse::is_mediawiki_xml("<mw:mediawiki>"), "an unbound prefix");
  require(!grparse::is_mediawiki_xml("<mediawiki xmlns:mw=\"\">"), "an unbound declaration");
  require(!grparse::is_mediawiki_xml("<mediawiki a=\"1\" a=\"2\">"), "a repeated attribute");
  require(!grparse::is_mediawiki_xml("<mediawiki x:a=\"1\">"), "an unbound attribute prefix");
  require(!grparse::is_mediawiki_xml("<mediawiki a=\"<\">"), "'<' in a value");
  require(!grparse::is_mediawiki_xml("<!DOCTYPE html>\n<mediawiki>"), "another DOCTYPE");
  require(!grparse::is_mediawiki_xml("<!DOCTYPE mediawiki"), "a DOCTYPE the head cuts");
  require(!grparse::is_mediawiki_xml(" <?xml version=\"1.0\"?><mediawiki>"),
          "a declaration after whitespace");
  require(!grparse::is_mediawiki_xml("<a/><?xml version=\"1.0\"?>"), "not a root of ours");
  require(!grparse::is_mediawiki_xml("text <mediawiki>"), "text before the root");
  require(!grparse::is_mediawiki_xml("<!-- a -- b --><mediawiki>"), "'--' in a comment");
  require(!grparse::is_mediawiki_xml("<mediawiki xmlns=\"http://www.mediawiki.org/xml/"),
          "a root tag the head cuts short");
  require(!grparse::is_mediawiki_xml("== Heading ==\n'''bold'''"), "wikitext has no root");
  require(!grparse::is_mediawiki_xml(""), "nothing");
}

void verify_tar_headers() {
  const std::string block = tar_block("golden/golden.xml");
  require(grparse::is_tar_header(block + "payload"), "a ustar header");
  require(!grparse::is_tar_header(block.substr(0, 511)), "a short block");
  require(!grparse::is_tar_header(std::string(512, '\0')), "an end-of-archive block");
  std::string bad = block;
  bad[0] = 'G';
  require(!grparse::is_tar_header(bad), "a checksum that does not match");
  require(!grparse::is_tar_header(std::string(kExport) + std::string(512, ' ')),
          "XML is no tar header");
}

void verify_gzip_head() {
  const std::string text(kExport);
  require_equal(grparse::gzip_head(gzip_member(text), 8192, 65536).value_or("<none>"), text,
                "one member inflates whole");
  require_equal(grparse::gzip_head(gzip_member(text), 10, 65536).value_or("<none>"),
                text.substr(0, 10), "the output stops at its cap");
  const std::string member = gzip_member(text);
  require(grparse::gzip_head(member.substr(0, member.size() - 4), 8192, 65536).has_value(),
          "a trailer the window cuts is not corrupt");
  require(grparse::gzip_head(member, 8192, 20).has_value(), "nor is deflate data it cuts");
  require_equal(grparse::gzip_head(gzip_member("one ") + std::string(7, '\0') + gzip_member("two"),
                                   8192, 65536)
                    .value_or("<none>"),
                std::string("one two"), "members continue the output across NUL padding");
  const std::string fields = gzip_member(
      text, 0x04 | 0x08 | 0x10, std::string("\x02\x00xy", 4) + "export.xml" + '\0' + "c" + '\0');
  require_equal(grparse::gzip_head(fields, 8192, 65536).value_or("<none>"), text,
                "extra, name and comment fields are skipped");
  std::string with_crc = std::string("\x1F\x8B\x08\x02", 4) + std::string("\0\0\0\0\0\x03", 6);
  const uint32_t header_crc = crc32_of(with_crc) & 0xFFFFu;
  with_crc += std::string{static_cast<char>(header_crc), static_cast<char>(header_crc >> 8)};
  with_crc += raw_deflate(text) + le32(crc32_of(text)) + le32(static_cast<uint32_t>(text.size()));
  require_equal(grparse::gzip_head(with_crc, 8192, 65536).value_or("<none>"), text,
                "a matching header CRC");
  with_crc[10] = static_cast<char>(with_crc[10] ^ 0x01);
  require(!grparse::gzip_head(with_crc, 8192, 65536).has_value(), "a bad header CRC");

  std::string bad_crc = member;
  bad_crc[bad_crc.size() - 8] = static_cast<char>(bad_crc[bad_crc.size() - 8] ^ 0x01);
  require(!grparse::gzip_head(bad_crc, 8192, 65536).has_value(), "a bad trailer CRC");
  require(!grparse::gzip_head(member + "junk", 8192, 65536).has_value(),
          "bytes after a member that start no member");
  std::string reserved = member;
  reserved[3] = static_cast<char>(0x20);
  require(!grparse::gzip_head(reserved, 8192, 65536).has_value(), "a reserved flag bit");
  std::string broken = member;
  broken[10] = static_cast<char>(0xFF);
  require(!grparse::gzip_head(broken, 8192, 65536).has_value(), "bad deflate data");
  require(!grparse::gzip_head(text, 8192, 65536).has_value(), "not gzip at all");
}

void verify_input_decisions() {
  using grparse::is_mediawiki_input;
  const std::string text(kExport);
  require(is_mediawiki_input("image/png", "page.wiki", "\x89PNG\r\n"),
          "a wikitext name decides whatever the bytes");
  require(is_mediawiki_input("application/gzip", "dump.xml.gz", gzip_member(text)),
          "a gzipped export");
  require(is_mediawiki_input("application/gzip", "page.WIKI.gz", gzip_member("== H ==")),
          "a gzipped wikitext name");
  require(!is_mediawiki_input("application/gzip", "page.txt.gz", gzip_member("== H ==")),
          "a gzipped text file with another name");
  require(!is_mediawiki_input("application/gzip", "page.wiki.gz",
                              gzip_member(tar_block("page.wiki") + std::string(512, 'x'))),
          "a tarball is never MediaWiki");
  const std::string corrupt = std::string("\x1F\x8B\x08\0\0\0\0\0\0\x03\xFF", 11) + "junk";
  require(!is_mediawiki_input("application/gzip", "page.wiki.gz", corrupt),
          "a corrupt gzip is not, whatever its name");
  require(is_mediawiki_input("application/gzip", "page.wiki.gz", std::string("\x1F\x8B\x08", 3)),
          "a header the bytes cut short is not corrupt, so the payload name decides");
  require(is_mediawiki_input("text/plain", "dump.xml", text),
          "an export the text ladder called text/plain, named .xml");
  require(is_mediawiki_input("text/plain", "document", text), "a nameless export");
  require(is_mediawiki_input("application/xml", "notes.txt", text),
          "an export whose type says XML");
  require(!is_mediawiki_input("text/plain", "notes.txt", text),
          "a text name and a text type keep their say");
  require(!is_mediawiki_input("text/html", "page.html", text), "an HTML type keeps its say");
  require(!is_mediawiki_input("application/xml", "paper.nxml", "<article/>"), "other XML");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("mediawiki-input-test", "ok",
                                     {
                                         verify_wikitext_names,
                                         verify_export_roots,
                                         verify_other_xml_is_not_an_export,
                                         verify_tar_headers,
                                         verify_gzip_head,
                                         verify_input_decisions,
                                     });
}
