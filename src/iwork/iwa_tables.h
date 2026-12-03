// TST table and cell extraction from iWork 2013+ IWA object graphs for Pages
// and Keynote.
#pragma once

#include <cstdint>
#include <map>

#include "grparse/iwork_tables.h"
#include "iwa_stream.h"

namespace grparse::iwork {

ReadResult extract_pages_iwa_tables(const std::map<uint64_t, IwaObject>& objects);
ReadResult extract_keynote_iwa_tables(const std::map<uint64_t, IwaObject>& objects);

}  // namespace grparse::iwork
