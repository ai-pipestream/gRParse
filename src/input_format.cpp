#include "grparse/input_format.h"

#include <algorithm>
#include <cctype>
#include <string>

#include "grparse/mediawiki_input.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

std::string lower_extension(const std::filesystem::path& filename) {
  std::string extension = filename.extension().string();
  std::ranges::transform(extension, extension.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return extension;
}

}  // namespace

std::optional<parsev1::InputFormat> input_format_for(
    std::string_view mimetype, const std::filesystem::path& filename) {
  const std::string ext = lower_extension(filename);
  std::string name = filename.filename().string();
  std::ranges::transform(name, name.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  // Wikitext is named, never sniffed: its bytes are plain text that may
  // hold anything, so the name decides before any type does (Docling's
  // order). Exports and gzipped files need the bytes: detect_input_format.
  if (is_wikitext_name(name)) return parsev1::INPUT_FORMAT_MEDIAWIKI;
  // iCalendar bodies sniff as plain text, so the name or the declared type
  // is what tells them apart from Markdown.
  if (mimetype == "text/calendar" || mimetype == "text/x-vcalendar" || ext == ".ics" ||
      ext == ".ical" || ext == ".ifb" || ext == ".icalendar") {
    return parsev1::INPUT_FORMAT_CALENDAR;
  }
  // Formats whose bytes sniff as their container (a zip, a gzip, JSON) and
  // which only the name tells apart, as the collector routing does.
  if (ext == ".dclx") return parsev1::INPUT_FORMAT_DCLX;
  if (name.ends_with(".tar.gz")) return parsev1::INPUT_FORMAT_METS_GBS;
  if (ext == ".boxnote") return parsev1::INPUT_FORMAT_BOXNOTE;

  if (mimetype == "application/pdf") return parsev1::INPUT_FORMAT_PDF;
  if (mimetype.starts_with("image/")) return parsev1::INPUT_FORMAT_IMAGE;
  // The macro-enabled and template OOXML variants are the same packages.
  if (mimetype == "application/vnd.openxmlformats-officedocument.wordprocessingml.document" ||
      mimetype == "application/vnd.openxmlformats-officedocument.wordprocessingml.template" ||
      mimetype == "application/vnd.ms-word.document.macroEnabled.12" ||
      mimetype == "application/vnd.ms-word.template.macroEnabled.12") {
    return parsev1::INPUT_FORMAT_DOCX;
  }
  if (mimetype == "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" ||
      mimetype == "application/vnd.openxmlformats-officedocument.spreadsheetml.template" ||
      mimetype == "application/vnd.ms-excel.sheet.macroEnabled.12" ||
      mimetype == "application/vnd.ms-excel.template.macroEnabled.12") {
    return parsev1::INPUT_FORMAT_XLSX;
  }
  if (mimetype ==
          "application/vnd.openxmlformats-officedocument.presentationml.presentation" ||
      mimetype == "application/vnd.openxmlformats-officedocument.presentationml.template" ||
      mimetype == "application/vnd.ms-powerpoint.presentation.macroEnabled.12" ||
      mimetype == "application/vnd.ms-powerpoint.template.macroEnabled.12") {
    return parsev1::INPUT_FORMAT_PPTX;
  }
  if (mimetype == "application/msword") return parsev1::INPUT_FORMAT_DOC;
  if (mimetype == "application/vnd.ms-excel") return parsev1::INPUT_FORMAT_XLS;
  if (mimetype == "application/vnd.ms-powerpoint") return parsev1::INPUT_FORMAT_PPT;
  if (mimetype == "application/vnd.oasis.opendocument.text") return parsev1::INPUT_FORMAT_ODT;
  if (mimetype == "application/vnd.oasis.opendocument.spreadsheet") {
    return parsev1::INPUT_FORMAT_ODS;
  }
  if (mimetype == "application/vnd.oasis.opendocument.presentation") {
    return parsev1::INPUT_FORMAT_ODP;
  }
  if (mimetype == "application/rtf" || mimetype == "text/rtf") return parsev1::INPUT_FORMAT_RTF;
  if (mimetype == "application/x-mimearchive" || mimetype == "multipart/related") {
    return parsev1::INPUT_FORMAT_MHTML;
  }
  if (mimetype == "application/epub+zip") return parsev1::INPUT_FORMAT_EPUB;
  if (mimetype == "message/rfc822" || mimetype == "application/vnd.ms-outlook") {
    return parsev1::INPUT_FORMAT_EMAIL;
  }
  if (mimetype == "text/html" || mimetype == "application/xhtml+xml") {
    return parsev1::INPUT_FORMAT_HTML;
  }
  if (mimetype == "text/markdown") return parsev1::INPUT_FORMAT_MD;
  if (mimetype == "text/csv") return parsev1::INPUT_FORMAT_CSV;
  if (mimetype == "application/json") return parsev1::INPUT_FORMAT_JSON_DOCLING;
  if (mimetype.starts_with("audio/")) return parsev1::INPUT_FORMAT_AUDIO;
  if (mimetype.starts_with("video/")) return parsev1::INPUT_FORMAT_VIDEO;
  if (mimetype == "application/vnd.apple.pages") return parsev1::INPUT_FORMAT_IWORK_PAGES;
  if (mimetype == "application/vnd.apple.keynote" ||
      mimetype == "application/x-iwork-keynote-sffkey") {
    return parsev1::INPUT_FORMAT_IWORK_KEYNOTE;
  }
  if (mimetype == "application/vnd.apple.numbers" ||
      mimetype == "application/x-iwork-numbers-sffnumbers") {
    return parsev1::INPUT_FORMAT_IWORK_NUMBERS;
  }
  if (mimetype == "application/x-afp" || mimetype == "application/vnd.ibm.modcap") {
    return parsev1::INPUT_FORMAT_AFP;
  }
  if (mimetype == "text/asciidoc" || ext == ".adoc" || ext == ".asciidoc") {
    return parsev1::INPUT_FORMAT_ASCIIDOC;
  }
  if (mimetype == "text/vtt" || ext == ".vtt") return parsev1::INPUT_FORMAT_VTT;
  if (mimetype == "application/x-latex" || mimetype == "text/x-tex" || ext == ".tex" ||
      ext == ".latex") {
    return parsev1::INPUT_FORMAT_LATEX;
  }
  // Plain text routes to the markup collector as Markdown, and that is the
  // InputFormat it parses as.
  if (mimetype == "text/plain") return parsev1::INPUT_FORMAT_MD;
  if (mimetype == "application/xml" || mimetype == "text/xml") {
    if (ext == ".xbrl") return parsev1::INPUT_FORMAT_XML_XBRL;
    // JATS / USPTO / DocLang are not distinguishable by MIME alone; leave
    // extension-based hints for the common cases and treat bare XML as JATS
    // only when the name says so.
    if (ext == ".nxml" || filename.string().find("jats") != std::string::npos) {
      return parsev1::INPUT_FORMAT_XML_JATS;
    }
    if (filename.string().find("uspto") != std::string::npos) {
      return parsev1::INPUT_FORMAT_XML_USPTO;
    }
    // .dclg is the DocLang document's own extension (the xml collector's
    // XML_DIALECT_DOCLANG); without it a DocLang file fell through to JATS.
    if (ext == ".dclg" || ext == ".doclang" ||
        filename.string().find("doclang") != std::string::npos) {
      return parsev1::INPUT_FORMAT_XML_DOCLANG;
    }
    return parsev1::INPUT_FORMAT_XML_JATS;
  }
  if (ext == ".md" || ext == ".markdown" || ext == ".txt") return parsev1::INPUT_FORMAT_MD;
  if (ext == ".html" || ext == ".htm") return parsev1::INPUT_FORMAT_HTML;
  if (ext == ".csv") return parsev1::INPUT_FORMAT_CSV;
  if (ext == ".pdf") return parsev1::INPUT_FORMAT_PDF;
  if (ext == ".docx" || ext == ".docm" || ext == ".dotx" || ext == ".dotm") {
    return parsev1::INPUT_FORMAT_DOCX;
  }
  if (ext == ".xlsx" || ext == ".xlsm" || ext == ".xltx" || ext == ".xltm") {
    return parsev1::INPUT_FORMAT_XLSX;
  }
  if (ext == ".pptx" || ext == ".pptm" || ext == ".potx" || ext == ".potm") {
    return parsev1::INPUT_FORMAT_PPTX;
  }
  if (ext == ".doc") return parsev1::INPUT_FORMAT_DOC;
  if (ext == ".xls") return parsev1::INPUT_FORMAT_XLS;
  if (ext == ".ppt") return parsev1::INPUT_FORMAT_PPT;
  if (ext == ".odt") return parsev1::INPUT_FORMAT_ODT;
  if (ext == ".ods") return parsev1::INPUT_FORMAT_ODS;
  if (ext == ".odp") return parsev1::INPUT_FORMAT_ODP;
  if (ext == ".rtf") return parsev1::INPUT_FORMAT_RTF;
  if (ext == ".mht" || ext == ".mhtml") return parsev1::INPUT_FORMAT_MHTML;
  if (ext == ".epub") return parsev1::INPUT_FORMAT_EPUB;
  if (ext == ".eml" || ext == ".msg") return parsev1::INPUT_FORMAT_EMAIL;
  if (ext == ".afp") return parsev1::INPUT_FORMAT_AFP;
  if (ext == ".key") return parsev1::INPUT_FORMAT_IWORK_KEYNOTE;
  if (ext == ".pages") return parsev1::INPUT_FORMAT_IWORK_PAGES;
  if (ext == ".numbers") return parsev1::INPUT_FORMAT_IWORK_NUMBERS;
  return std::nullopt;
}

std::optional<parsev1::InputFormat> detect_input_format(
    std::string_view mimetype, const std::filesystem::path& filename, std::string_view bytes) {
  if (is_mediawiki_input(mimetype, filename, bytes)) return parsev1::INPUT_FORMAT_MEDIAWIKI;
  return input_format_for(mimetype, filename);
}

bool input_format_unparsed(parsev1::InputFormat format) {
  return format == parsev1::INPUT_FORMAT_CALENDAR || format == parsev1::INPUT_FORMAT_MEDIAWIKI;
}

bool from_formats_allows(const google::protobuf::RepeatedField<int>& from_formats,
                         parsev1::InputFormat detected) {
  if (from_formats.empty()) return true;
  for (const int raw : from_formats) {
    if (static_cast<parsev1::InputFormat>(raw) == detected) return true;
  }
  return false;
}

}  // namespace grparse
