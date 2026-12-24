// The serial numbers of an Excel workbook's dates as wall-clock dates.
#pragma once

#include "ai/pipestream/document/v1/document.pb.h"
#include "calamine/v1/calamine_service.pb.h"

namespace grparse {

// Sets `when` to the serial's date and time, to the nearest second. The epoch
// matches calamine's own conversion: 1899-12-30 for the 1900 date system (which
// absorbs the phantom 1900-02-29 the way calamine does), 1904-01-01 for the
// 1904 one. Returns whether a spreadsheet displays the serial cut off to the
// second before: a sum of times is often a hair under the moment it means.
bool excel_serial_civil(const calamine::v1::ExcelDateTime& serial,
                        ai::pipestream::document::v1::CivilDateTime* when);

}  // namespace grparse
