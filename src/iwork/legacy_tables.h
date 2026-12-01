// iWork '09 (and earlier) XML table and typed cell extraction for Pages
// (index.xml[.gz]) and Keynote (index.apxl[.gz]).
#pragma once

#include <string_view>

#include "grparse/iwork_tables.h"

namespace grparse::iwork {

ReadResult extract_pages_legacy_xml_tables(std::string_view xml_bytes);
ReadResult extract_keynote_legacy_xml_tables(std::string_view xml_bytes);

}  // namespace grparse::iwork
