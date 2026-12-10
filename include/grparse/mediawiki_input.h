#pragma once

#include <filesystem>
#include <string_view>

namespace grparse {

// Docling's MediaWiki input probe (docling/utils/mediawiki_input.py and
// DocumentConverter._guess_format in v2.157.0, InputFormat.MEDIAWIKI), so a
// request is told the same thing Docling would decide about its bytes.

// A name that ends in .wiki or .wikitext, in any case. Docling decides on
// the name alone, before the bytes, because wikitext may hold byte
// sequences that look like a binary signature.
bool is_wikitext_name(std::string_view filename);

// Whether the XML whose first bytes are `head` is a MediaWiki export: its
// root element is mediawiki in no namespace or in one that starts with
// http(s)://www.mediawiki.org/xml/export-, or its DOCTYPE names mediawiki.
// The prolog before it may hold an XML declaration (only at the very
// start), comments, processing instructions and whitespace; anything else,
// a root tag the head cuts short, or an element prefix the root does not
// bind is not an export, as expat would reject it. The head is read as
// UTF-8 (a BOM is skipped) or, behind a UTF-16 BOM, as UTF-16.
bool is_mediawiki_xml(std::string_view head);

// Whether a tar archive starts here: a 512-byte header block that is not
// all NUL and whose checksum field matches the block, as Python's
// tarfile.TarInfo.frombuf accepts it. A gzip whose payload is a tarball is
// a METS export candidate, never MediaWiki.
bool is_tar_header(std::string_view head);

// Docling's decision for one input, from the resolved mimetype, the name
// and the bytes:
//   - a .wiki or .wikitext name is MediaWiki whatever the bytes;
//   - a gzip (application/gzip) is opened as far as its first 8 KiB of
//     output from at most 64 KiB of input (gzip_head): a tarball inside is
//     not MediaWiki, an export root inside is, and so is a payload name
//     (the name less .gz) that is a wikitext name; a corrupt gzip is not;
//   - an unknown, octet-stream or XML type whose first 8 KiB hold an
//     export root (is_mediawiki_xml) is.
// Every other input is not.
bool is_mediawiki_input(std::string_view mimetype, const std::filesystem::path& filename,
                        std::string_view bytes);

}  // namespace grparse
