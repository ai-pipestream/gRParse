// The mimetype ladder, rung by rung, as a table: every magic signature the
// sniffer knows with the bytes that trigger it, every extension the name
// table maps, and the evidence each resolution rests on.  The point is to
// pin the ladder itself, so a rewrite of the sniffer into a data table has a
// fixed set of inputs and answers to hold to.  Signature coverage against the
// real corpus lives in content_sniff_test.cpp; precedence findings from the
// bucket eval live in content_sniff_precedence_test.cpp.

#include <cstdint>
#include <string>
#include <vector>

#include "grparse/confluence_storage.h"
#include "grparse/content_sniff.h"
#include "support/check.h"
#include "support/ebml.h"

using grparse_test::require;
using grparse_test::require_equal;

namespace {

// One rung: the leading bytes and the mimetype they declare.
struct SniffCase {
  std::string bytes;
  std::string mimetype;
  std::string what;
};

// A zip whose first local entry is an uncompressed "mimetype" file, the
// OpenDocument and EPUB convention the sniffer reads before anything else.
std::string zip_with_mimetype_entry(const std::string& mimetype) {
  std::string zip = "PK\x03\x04";
  zip.append(4, '\0');                                // version, flags
  zip.append(2, '\0');                                // method 0 (stored)
  zip.append(8, '\0');                                // time, date, crc
  const auto le32 = [&zip](std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      zip.push_back(static_cast<char>((value >> shift) & 0xff));
    }
  };
  const auto le16 = [&zip](std::uint16_t value) {
    zip.push_back(static_cast<char>(value & 0xff));
    zip.push_back(static_cast<char>((value >> 8) & 0xff));
  };
  le32(static_cast<std::uint32_t>(mimetype.size()));  // compressed size
  le32(static_cast<std::uint32_t>(mimetype.size()));  // uncompressed size
  le16(8);                                            // name length
  le16(0);                                            // extra length
  zip.append("mimetype");
  zip.append(mimetype);
  return zip;
}

// A zip that names one package part in its head, which is how the sniffer
// tells the OOXML families apart.
std::string zip_naming(const std::string& entry) {
  std::string zip = "PK\x03\x04";
  zip.append(26, '\0');
  zip.append(entry);
  return zip;
}

void verify_every_container_signature() {
  const SniffCase cases[] = {
      {zip_with_mimetype_entry("application/vnd.oasis.opendocument.text"),
       "application/vnd.oasis.opendocument.text",
       "a stored mimetype entry is the archive's own declaration"},
      {zip_with_mimetype_entry("application/epub+zip"), "application/epub+zip",
       "an epub declares itself the same way"},
      {zip_naming("word/document.xml"),
       "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
       "the word package part names a docx"},
      {zip_naming("xl/workbook.xml"),
       "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
       "the workbook part names an xlsx"},
      {zip_naming("ppt/presentation.xml"),
       "application/vnd.openxmlformats-officedocument.presentationml.presentation",
       "the presentation part names a pptx"},
      {zip_naming("META-INF/container.xml"), "application/epub+zip",
       "an epub without a mimetype entry is named by its container"},
      {zip_naming("some/other/entry.txt"), "application/zip",
       "a zip that names no known part is a plain archive"},
      {zip_naming("Index/Document.iwa") + "Index/MasterSlide-1.iwa", "application/vnd.apple.keynote",
       "an iWork container with slide archives is a Keynote deck"},
      {zip_naming("Index/Document.iwa") + "Index/CalculationEngine.iwa", "application/zip",
       "an iWork container without slides is Pages or Numbers, which only the name decides"},
  };
  for (const SniffCase& one : cases) {
    require_equal(grparse::sniff_mimetype(one.bytes), one.mimetype, one.what);
  }
}

void verify_every_binary_signature() {
  const SniffCase cases[] = {
      {"%PDF-1.7\n", "application/pdf", "the PDF header"},
      {std::string("\x89PNG\r\n\x1a\n", 8), "image/png", "the PNG signature"},
      {std::string("\xff\xd8\xff\xe0", 4), "image/jpeg", "the JPEG start of image"},
      {"GIF87a", "image/gif", "the older GIF signature"},
      {"GIF89a", "image/gif", "the newer GIF signature"},
      {std::string("II*\0", 4), "image/tiff", "little-endian TIFF"},
      {std::string("MM\0*", 4), "image/tiff", "big-endian TIFF"},
      {std::string("RIFF\x10\x00\x00\x00WEBPVP8 ", 16), "image/webp",
       "WebP inside a RIFF container"},
      {std::string("BM\x76\x00\x00\x00\x00\x00\x00\x00\x36\x00\x00\x00", 14), "image/bmp",
       "the BMP signature, which needs a full header to count"},
      {std::string("\x1f\x8b\x08", 3), "application/gzip", "the gzip signature"},
      {"WARC/1.1\r\n", "application/warc", "the WARC record header"},
      {"{\\rtf1\\ansi", "application/rtf", "the RTF header"},
      {"%!PS-Adobe-3.0", "application/postscript", "the PostScript header"},
      {std::string("\x1A\x45\xDF\xA3", 4), "video/x-matroska",
       "the EBML magic of an unnamed Matroska upload"},
  };
  for (const SniffCase& one : cases) {
    require_equal(grparse::sniff_mimetype(one.bytes), one.mimetype, one.what);
  }
}

void verify_the_signatures_that_deliberately_say_nothing() {
  require_equal(grparse::sniff_mimetype(""), "", "empty bytes declare nothing");
  require_equal(grparse::sniff_mimetype(std::string("\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1", 8)), "",
                "a compound-file container does not say which office format it holds");
  require_equal(grparse::sniff_mimetype(std::string("\x00\x01\x02\x03", 4)), "",
                "arbitrary binary declares nothing");
  require_equal(grparse::sniff_mimetype(std::string("RIFF\x10\x00\x00\x00WAVEfmt ", 16)), "",
                "a RIFF container that is not WebP falls through the raster rung");
  require_equal(grparse::sniff_mimetype("BM"), "text/plain",
                "a BMP signature without its header is not a raster, and those two bytes are "
                "valid text, so the text rung answers instead");
}

void verify_every_text_signature() {
  const SniffCase cases[] = {
      {"<!DOCTYPE html><html></html>", "text/html", "an HTML doctype"},
      {"<!doctype HTML>", "text/html", "the doctype is matched without case"},
      {"<html lang=\"en\">", "text/html", "a leading html tag"},
      {"\xef\xbb\xbf   <html>", "text/html", "a byte order mark and whitespace are skipped"},
      {"<?xml version=\"1.0\"?><root/>", "application/xml", "an XML declaration"},
      {"<?xml version=\"1.0\"?><html xmlns=\"\"/>", "application/xhtml+xml",
       "an html root behind the declaration is XHTML"},
      {"<?xml version=\"1.0\"?><svg xmlns=\"\"/>", "image/svg+xml",
       "an svg root behind the declaration is SVG"},
      {"<svg viewBox=\"0 0 1 1\"/>", "image/svg+xml", "a leading svg tag"},
      {"<div><body>x</body></div>", "text/html", "a fragment that names a body tag"},
      {"From: a@b\r\nTo: c@d\r\n\r\nbody", "message/rfc822", "two RFC 822 header lines"},
      {"From: <Saved by Blink>\r\nSubject: page\r\nMIME-Version: 1.0\r\n"
       "Content-Type: multipart/related;\r\n\ttype=\"text/html\";\r\n\tboundary=\"----x\"\r\n\r\n",
       "multipart/related", "a saved web archive is told from mail by its Content-Type"},
      {"From: a@b\r\nSubject: s\r\nContent-Type: text/plain\r\n\r\nbody", "message/rfc822",
       "a mail whose Content-Type is not multipart/related stays mail"},
      {"{\"a\": 1}", "application/json", "a bracketed object"},
      {"[1, 2, 3]\n", "application/json", "a bracketed array"},
      {"# Heading\n\ntext\n", "text/markdown", "a markdown heading"},
      {"---\ntitle: x\n", "text/markdown", "front matter"},
      {"```\ncode\n```\n", "text/markdown", "a fenced block"},
      {"| a | b |\n|---|---|\n", "text/markdown", "a table rule"},
      {"see [the docs](http://x/)\n", "text/markdown", "an inline link"},
      {"- one\n- two\n", "text/markdown", "two bullet lines"},
      {"1. one\n2. two\n", "text/markdown", "two numbered lines"},
      {"Just prose.\n", "text/plain", "text with no markers at all"},
      {"caf\xc3\xa9 au lait\n", "text/plain", "valid UTF-8 beyond ASCII is still text"},
  };
  for (const SniffCase& one : cases) {
    require_equal(grparse::sniff_mimetype(one.bytes), one.mimetype, one.what);
  }
}

void verify_a_body_that_is_not_text_falls_off_the_ladder() {
  require_equal(grparse::sniff_mimetype(std::string("hello\0world", 11)), "",
                "a NUL byte disqualifies a body from the text rungs");
  require_equal(grparse::sniff_mimetype("\x07\x07"), "",
                "a control byte outside the whitespace family disqualifies a body");
  require_equal(grparse::sniff_mimetype("\xc3\x28"), "",
                "a malformed UTF-8 sequence disqualifies a body");
  require_equal(grparse::sniff_mimetype("   \n\t  "), "",
                "a body of nothing but whitespace declares nothing");
  require_equal(grparse::sniff_mimetype("{\"a\": 1"), "text/plain",
                "an unterminated object is not JSON, only text");
}

void verify_the_extension_table() {
  const struct {
    std::string name;
    std::string mimetype;
  } cases[] = {
      {"a.pdf", "application/pdf"},
      {"a.jpg", "image/jpeg"},
      {"a.jpeg", "image/jpeg"},
      {"a.tif", "image/tiff"},
      {"a.tiff", "image/tiff"},
      {"a.png", "image/png"},
      {"a.gif", "image/gif"},
      {"a.webp", "image/webp"},
      {"a.bmp", "image/bmp"},
      {"a.docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
      {"a.xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
      {"a.pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
      {"a.odt", "application/vnd.oasis.opendocument.text"},
      {"a.ods", "application/vnd.oasis.opendocument.spreadsheet"},
      {"a.odp", "application/vnd.oasis.opendocument.presentation"},
      {"a.doc", "application/msword"},
      {"a.xls", "application/vnd.ms-excel"},
      {"a.ppt", "application/vnd.ms-powerpoint"},
      {"a.csv", "text/csv"},
      {"a.rtf", "application/rtf"},
      {"a.epub", "application/epub+zip"},
      {"a.eml", "message/rfc822"},
      {"a.msg", "application/vnd.ms-outlook"},
      {"a.mht", "application/x-mimearchive"},
      {"a.mhtml", "application/x-mimearchive"},
      {"a.pages", "application/vnd.apple.pages"},
      {"a.numbers", "application/vnd.apple.numbers"},
      {"a.key", "application/vnd.apple.keynote"},
      {"a.afp", "application/x-afp"},
      {"a.xml", "application/xml"},
      {"a.nxml", "application/xml"},
      {"a.xbrl", "application/xml"},
      {"a.html", "text/html"},
      {"a.htm", "text/html"},
      {"a.xhtml", "application/xhtml+xml"},
      {"a.md", "text/markdown"},
      {"a.markdown", "text/markdown"},
      {"a.txt", "text/plain"},
      {"a.json", "application/json"},
      {"a.warc", "application/warc"},
      {"a.mp3", "audio/mpeg"},
      {"a.wav", "audio/wav"},
      {"a.m4a", "audio/mp4"},
      {"a.flac", "audio/flac"},
      {"a.ogg", "audio/ogg"},
      {"a.oga", "audio/ogg"},
      {"a.opus", "audio/ogg"},
      {"a.mp4", "video/mp4"},
      {"a.m4v", "video/mp4"},
      {"a.mkv", "video/x-matroska"},
      {"a.webm", "video/webm"},
      {"a.mov", "video/quicktime"},
  };
  for (const auto& one : cases) {
    require_equal(grparse::extension_mimetype(one.name), one.mimetype,
                  one.name + " maps by its extension");
    require_equal(grparse::extension_mimetype("A" + one.name.substr(1)), one.mimetype,
                  one.name + " maps whatever the case of its stem");
  }
}

void verify_the_extension_table_is_case_insensitive_and_closed() {
  require_equal(grparse::extension_mimetype("REPORT.PDF"), "application/pdf",
                "an upper-case extension maps like its lower-case spelling");
  require_equal(grparse::extension_mimetype("archive.tar.gz"), "application/octet-stream",
                "an extension the table does not name never masquerades as anything");
  require_equal(grparse::extension_mimetype("noextension"), "application/octet-stream",
                "a name with no extension falls back");
  require_equal(grparse::extension_mimetype("a.vtt"), "application/octet-stream",
                "the subtitle extension is not in the table, whatever the resolver's "
                "comment lists");
  require_equal(grparse::extension_mimetype("page.storage.xhtml"),
                grparse::kConfluenceStorageMimetype,
                "the wiki storage suffix outranks the plain xhtml extension");
  require_equal(grparse::extension_mimetype("page.confluence"),
                grparse::kConfluenceStorageMimetype,
                "the other wiki storage suffix does too");
}

void verify_ebml_doctype_selects_matroska_or_webm() {
  using namespace grparse_test;
  const std::string webm = ebml::element(ebml::kDocType, "webm");
  const SniffCase cases[] = {
      {ebml::muxed("matroska"), "video/x-matroska", "a muxed Matroska header"},
      {ebml::muxed("webm"), "video/webm", "a muxed WebM header, DocType after four elements"},
      {ebml::header(webm), "video/webm", "DocType as the only child"},
      {ebml::header(ebml::element(ebml::kVoid, "") + webm), "video/webm",
       "DocType after an empty element"},
      {ebml::header(ebml::element(ebml::kVoid, std::string(300, '\0'), 2) + webm, 2),
       "video/webm", "a header longer than one size byte holds"},
      {ebml::header(ebml::element(ebml::kDocType, std::string("webm\0", 5))), "video/webm",
       "DocType ended by one zero byte"},
      {ebml::header(ebml::element(ebml::kDocType, std::string("webm\0\0\0\0", 8))),
       "video/webm", "DocType padded to the length of matroska"},
      {ebml::header(ebml::element(ebml::kDocType, "webmx")), "video/x-matroska",
       "a longer DocType is not webm"},
      {ebml::header(ebml::element(ebml::kDocType, "")), "video/x-matroska", "an empty DocType"},
      {ebml::header(ebml::element(ebml::kVoid, "webm")), "video/x-matroska",
       "webm outside DocType means nothing"},
      {ebml::kMagic + "junk", "video/x-matroska",
       "EBML magic without a readable DocType still names Matroska"},
      {ebml::kMagic + std::string("\0", 1) + webm, "video/x-matroska",
       "an invalid header size"},
      {ebml::header(std::string("\0", 1) + webm), "video/x-matroska", "an invalid child ID"},
  };
  for (const SniffCase& one : cases) {
    require_equal(grparse::sniff_mimetype(one.bytes), one.mimetype, one.what);
  }

  for (size_t width = 1; width <= 8; ++width) {
    const std::string what = " with " + std::to_string(width) + "-byte sizes";
    const std::string children = ebml::element(ebml::kVoid, "zz", width) +
                                 ebml::element(ebml::kDocType, "webm", width);
    require_equal(grparse::sniff_mimetype(ebml::header(children, width)), "video/webm",
                  "a WebM header" + what);
    const std::string open = ebml::kMagic + ebml::unknown_size(width);
    require_equal(grparse::sniff_mimetype(
                      open + ebml::element(ebml::kVoid, std::string(200, 'z'), 2) + webm),
                  "video/webm", "an unknown-sized header" + what);
    require_equal(grparse::sniff_mimetype(open + ebml::element(ebml::kSegment, "zz") + webm),
                  "video/x-matroska", "an unknown-sized header ends at the Segment" + what);
  }

  const grparse::MimetypeResolution unnamed =
      grparse::resolve_mimetype("", ebml::muxed("matroska"), "upload");
  require_equal(unnamed.mimetype, "video/x-matroska",
                "an unnamed Matroska upload with no declared type sniffs from the bytes");
  require_equal(unnamed.evidence, "magic",
                "the unnamed Matroska resolution rests on the magic rung");
  const grparse::MimetypeResolution unnamed_webm =
      grparse::resolve_mimetype("", ebml::muxed("webm"), "upload");
  require_equal(unnamed_webm.mimetype, "video/webm",
                "an unnamed WebM upload sniffs as video/webm");
  require_equal(unnamed_webm.evidence, "magic",
                "the unnamed WebM resolution rests on the magic rung");
}

void verify_ebml_children_stay_inside_the_header() {
  using namespace grparse_test;
  const std::string webm = ebml::element(ebml::kDocType, "webm");
  const std::string wide = ebml::element(ebml::kDocType, "webm", 2);
  for (const std::string& child : {webm, wide}) {
    for (size_t inside = 0; inside < child.size(); ++inside) {
      require_equal(grparse::sniff_mimetype(ebml::kMagic + ebml::size(inside) + child),
                    "video/x-matroska",
                    "DocType with " + std::to_string(inside) + " of " +
                        std::to_string(child.size()) + " bytes inside the header");
    }
    require_equal(grparse::sniff_mimetype(ebml::header(child)), "video/webm",
                  "DocType that ends with the header");
  }
  require_equal(grparse::sniff_mimetype(ebml::kMagic + ebml::size(1) +
                                        ebml::element(ebml::kVoid, "zz") + webm),
                "video/x-matroska", "a child that crosses the header end stops the walk");
  require_equal(grparse::sniff_mimetype(ebml::header(ebml::kVoid + ebml::unknown_size() +
                                                     std::string(127, 'z') + webm, 2)),
                "video/x-matroska", "a child of unknown size stops the walk");
  require_equal(grparse::sniff_mimetype(ebml::header(
                    ebml::kVoid + ebml::size((uint64_t{1} << 56) - 2, 8) + webm)),
                "video/x-matroska", "the largest child size stops the walk");

  const std::string whole = ebml::header(webm);
  for (size_t cut = ebml::kMagic.size(); cut < whole.size(); ++cut) {
    require_equal(grparse::sniff_mimetype(whole.substr(0, cut)), "video/x-matroska",
                  "a header cut after " + std::to_string(cut) + " bytes");
  }
}

void verify_the_evidence_names_the_rung_that_answered() {
  const struct {
    std::string declared;
    std::string bytes;
    std::string name;
    std::string mimetype;
    std::string evidence;
    std::string what;
  } cases[] = {
      {"application/pdf", "not really a pdf", "x.txt", "application/pdf", "declared",
       "an explicit request content type wins outright"},
      {"text/html; charset=utf-8", "x", "x.bin", "text/html", "declared",
       "a declared type is trimmed of its parameters"},
      {"application/octet-stream", "%PDF-1.4", "x.bin", "application/pdf", "magic",
       "the generic declared type steps aside for the bytes"},
      {"   ", "%PDF-1.4", "x.bin", "application/pdf", "magic",
       "a blank declared type steps aside too"},
      {"Application/Octet-Stream", "%PDF-1.4", "x.bin", "application/pdf", "magic",
       "the generic declared type steps aside in any case"},
      {"  text/html", "x", "x.bin", "text/html", "declared",
       "leading whitespace is trimmed from a declared type"},
      {"", "%PDF-1.4", "x.docx", "application/pdf", "magic",
       "the bytes outrank the name"},
      {"", "\xff\xfe", "report.docx",
       "application/vnd.openxmlformats-officedocument.wordprocessingml.document", "extension",
       "bytes that say nothing leave the name to answer"},
      {"", "\xff\xfe", "blob", "application/octet-stream", "fallback",
       "nothing to go on ends at the fallback"},
      {"", "<p>markup</p>", "page.storage.xhtml", grparse::kConfluenceStorageMimetype,
       "extension", "the wiki storage suffix is a declaration a sniff cannot see"},
  };
  for (const auto& one : cases) {
    const grparse::MimetypeResolution got =
        grparse::resolve_mimetype(one.declared, one.bytes, one.name);
    require_equal(got.mimetype, one.mimetype, one.what);
    require_equal(got.evidence, one.evidence, one.what + " (evidence)");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("content-sniff-ladder-test", "ok", {
      verify_every_container_signature,
      verify_every_binary_signature,
      verify_ebml_doctype_selects_matroska_or_webm,
      verify_ebml_children_stay_inside_the_header,
      verify_the_signatures_that_deliberately_say_nothing,
      verify_every_text_signature,
      verify_a_body_that_is_not_text_falls_off_the_ladder,
      verify_the_extension_table,
      verify_the_extension_table_is_case_insensitive_and_closed,
      verify_the_evidence_names_the_rung_that_answered,
  });
}
