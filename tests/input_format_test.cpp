#include <cstdlib>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>

#include "grparse/content_sniff.h"
#include "grparse/input_format.h"
#include "support/check.h"
#include "support/ebml.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;

void require_format(std::string_view mime, const std::string& name,
                    parsev1::InputFormat expected, const std::string& what) {
  const auto got = grparse::input_format_for(mime, name);
  require(got.has_value(), what + ": expected a mapped InputFormat");
  if (*got != expected) {
    throw std::runtime_error(what + ": expected " + parsev1::InputFormat_Name(expected) +
                             ", got " + parsev1::InputFormat_Name(*got));
  }
}

void verify_common_mime_mappings() {
  require_format("application/pdf", "a.pdf", parsev1::INPUT_FORMAT_PDF, "pdf");
  require_format("image/png", "a.png", parsev1::INPUT_FORMAT_IMAGE, "png");
  require_format("application/vnd.openxmlformats-officedocument.wordprocessingml.document",
                 "a.docx", parsev1::INPUT_FORMAT_DOCX, "docx");
  require_format("application/msword", "a.doc", parsev1::INPUT_FORMAT_DOC, "doc");
  require_format("application/rtf", "a.rtf", parsev1::INPUT_FORMAT_RTF, "rtf");
  require_format("application/x-mimearchive", "a.mhtml", parsev1::INPUT_FORMAT_MHTML,
                 "mhtml");
  require_format("application/epub+zip", "a.epub", parsev1::INPUT_FORMAT_EPUB, "epub");
  require_format("message/rfc822", "a.eml", parsev1::INPUT_FORMAT_EMAIL, "eml");
  require_format("text/markdown", "a.md", parsev1::INPUT_FORMAT_MD, "md");
  require_format("text/html", "a.html", parsev1::INPUT_FORMAT_HTML, "html");
  require_format("text/csv", "a.csv", parsev1::INPUT_FORMAT_CSV, "csv");
  require_format("text/calendar", "a.ics", parsev1::INPUT_FORMAT_CALENDAR, "ics mime");
  require_format("text/plain", "invite.ics", parsev1::INPUT_FORMAT_CALENDAR, "ics extension");
  require_format("application/octet-stream", "invite.ifb", parsev1::INPUT_FORMAT_CALENDAR,
                 "ifb extension");
  require_format("audio/mpeg", "a.mp3", parsev1::INPUT_FORMAT_AUDIO, "mp3");
  require_format("video/mp4", "a.mp4", parsev1::INPUT_FORMAT_VIDEO, "mp4");
  require_format("application/x-afp", "a.afp", parsev1::INPUT_FORMAT_AFP, "afp");
  require_format("application/vnd.ibm.modcap", "a.afp", parsev1::INPUT_FORMAT_AFP,
                 "modcap");
  require_format("application/vnd.apple.pages", "a.pages",
                 parsev1::INPUT_FORMAT_IWORK_PAGES, "pages");
  require_format("application/vnd.apple.keynote", "a.key",
                 parsev1::INPUT_FORMAT_IWORK_KEYNOTE, "keynote");
  require_format("application/x-iwork-keynote-sffkey", "a.key",
                 parsev1::INPUT_FORMAT_IWORK_KEYNOTE, "keynote-sffkey");
  require_format("application/vnd.apple.numbers", "a.numbers",
                 parsev1::INPUT_FORMAT_IWORK_NUMBERS, "numbers");
  require_format("application/x-iwork-numbers-sffnumbers", "a.numbers",
                 parsev1::INPUT_FORMAT_IWORK_NUMBERS, "numbers-sffnumbers");
  require(parsev1::INPUT_FORMAT_IWORK_NUMBERS == 36, "IWORK_NUMBERS keeps serve tag 36");
  require_format("text/plain", "Page.WIKI", parsev1::INPUT_FORMAT_MEDIAWIKI, ".wiki");
  require_format("image/png", "notes.wikitext", parsev1::INPUT_FORMAT_MEDIAWIKI,
                 "a wikitext name over any type");
  require(parsev1::INPUT_FORMAT_MEDIAWIKI == 38, "MEDIAWIKI is InputFormat 38");
}

// What only the bytes tell: a MediaWiki export in XML, bare or gzipped
// (the probe itself is mediawiki-input-test's).
void verify_detected_formats() {
  const std::string export_xml =
      "<mediawiki xmlns=\"http://www.mediawiki.org/xml/export-0.11/\"><page/></mediawiki>";
  const auto detected = [](std::string_view mime, const std::string& name, std::string_view bytes) {
    const auto format = grparse::detect_input_format(mime, name, bytes);
    return format.has_value() ? parsev1::InputFormat_Name(*format) : std::string("none");
  };
  require(detected("text/plain", "dump.xml", export_xml) == "INPUT_FORMAT_MEDIAWIKI",
          "an export named .xml, which the text ladder calls text/plain");
  require(detected("application/xml", "paper.nxml", "<article/>") == "INPUT_FORMAT_XML_JATS",
          "other XML keeps its mapping");
  require(detected("text/plain", "page.wiki", "anything") == "INPUT_FORMAT_MEDIAWIKI",
          "a wikitext name");
  for (const char* doctype : {"matroska", "webm"}) {
    const std::string bytes = grparse_test::ebml::muxed(doctype);
    require(detected(grparse::resolve_mimetype("", bytes, "upload").mimetype, "upload", bytes) ==
                "INPUT_FORMAT_VIDEO",
            std::string("unnamed ") + doctype + " bytes are video");
  }
  require(detected("application/octet-stream", "blob", "\x01\x02") == "none",
          "bytes nothing maps");
  require(grparse::input_format_unparsed(parsev1::INPUT_FORMAT_MEDIAWIKI) &&
              grparse::input_format_unparsed(parsev1::INPUT_FORMAT_CALENDAR),
          "no collector reads MediaWiki or iCalendar");
  require(!grparse::input_format_unparsed(parsev1::INPUT_FORMAT_MD) &&
              !grparse::input_format_unparsed(parsev1::INPUT_FORMAT_XML_JATS),
          "Markdown and JATS have collectors");
}

// Formats only the name tells apart from their container, the OOXML macro
// and template variants, and plain text (which parses as Markdown).
void verify_container_and_variant_mappings() {
  require_format("application/zip", "a.dclx", parsev1::INPUT_FORMAT_DCLX, "dclx");
  require_format("application/xml", "notes.dclg", parsev1::INPUT_FORMAT_XML_DOCLANG,
                 "a DocLang document by its own extension, not bare XML read as JATS");
  require_format("application/gzip", "books.TAR.GZ", parsev1::INPUT_FORMAT_METS_GBS, "mets");
  require_format("application/json", "a.boxnote", parsev1::INPUT_FORMAT_BOXNOTE, "boxnote");
  require_format("text/plain", "a.txt", parsev1::INPUT_FORMAT_MD, "text/plain");
  require_format("application/octet-stream", "a.txt", parsev1::INPUT_FORMAT_MD, ".txt");
  require_format("text/plain", "a.adoc", parsev1::INPUT_FORMAT_ASCIIDOC, "adoc stays adoc");
  require_format("application/vnd.ms-excel.sheet.macroEnabled.12", "a.xlsm",
                 parsev1::INPUT_FORMAT_XLSX, "xlsm mime");
  require_format("application/octet-stream", "a.docm", parsev1::INPUT_FORMAT_DOCX, "docm");
  require_format("application/octet-stream", "a.pptm", parsev1::INPUT_FORMAT_PPTX, "pptm");
  require_format("application/octet-stream", "a.xltx", parsev1::INPUT_FORMAT_XLSX, "xltx");
  // The legacy and ODF formats fall back to their extension like the OOXML
  // ones when the sniffer names only the container.
  require_format("application/octet-stream", "a.XLS", parsev1::INPUT_FORMAT_XLS, ".xls");
  require_format("application/octet-stream", "a.ppt", parsev1::INPUT_FORMAT_PPT, ".ppt");
  require_format("application/zip", "a.odt", parsev1::INPUT_FORMAT_ODT, ".odt");
  require_format("application/zip", "a.ods", parsev1::INPUT_FORMAT_ODS, ".ods");
  require_format("application/zip", "a.odp", parsev1::INPUT_FORMAT_ODP, ".odp");
  require_format("application/zip", "a.key", parsev1::INPUT_FORMAT_IWORK_KEYNOTE, ".key");
  require_format("application/zip", "a.pages", parsev1::INPUT_FORMAT_IWORK_PAGES,
                 ".pages");
  require_format("application/zip", "a.numbers", parsev1::INPUT_FORMAT_IWORK_NUMBERS,
                 ".numbers");
}

void verify_allowlist() {
  google::protobuf::RepeatedField<int> empty;
  require(grparse::from_formats_allows(empty, parsev1::INPUT_FORMAT_PDF),
          "empty from_formats allows everything");

  google::protobuf::RepeatedField<int> pdf_only;
  pdf_only.Add(parsev1::INPUT_FORMAT_PDF);
  require(grparse::from_formats_allows(pdf_only, parsev1::INPUT_FORMAT_PDF),
          "pdf allowlist accepts pdf");
  require(!grparse::from_formats_allows(pdf_only, parsev1::INPUT_FORMAT_MD),
          "pdf allowlist rejects md");

  google::protobuf::RepeatedField<int> calendar_only;
  calendar_only.Add(parsev1::INPUT_FORMAT_CALENDAR);
  require(grparse::from_formats_allows(calendar_only, parsev1::INPUT_FORMAT_CALENDAR),
          "a calendar allowlist accepts calendar");
  require(!grparse::from_formats_allows(calendar_only, parsev1::INPUT_FORMAT_MD),
          "naming CALENDAR alone does not allow a parsed format");
  calendar_only.Add(parsev1::INPUT_FORMAT_MD);
  require(grparse::from_formats_allows(calendar_only, parsev1::INPUT_FORMAT_MD),
          "CALENDAR beside MD allows the parsed format");
  require(grparse::from_formats_allows(calendar_only, parsev1::INPUT_FORMAT_CALENDAR),
          "the same list still allows CALENDAR");

  google::protobuf::RepeatedField<int> mediawiki_only;
  mediawiki_only.Add(parsev1::INPUT_FORMAT_MEDIAWIKI);
  require(!grparse::from_formats_allows(mediawiki_only, parsev1::INPUT_FORMAT_MD),
          "naming MEDIAWIKI alone does not allow a parsed format");
}

}  // namespace

int main() {
  try {
    verify_common_mime_mappings();
    verify_container_and_variant_mappings();
    verify_detected_formats();
    verify_allowlist();
  } catch (const std::exception& ex) {
    std::println(stderr, "{}", ex.what());
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
