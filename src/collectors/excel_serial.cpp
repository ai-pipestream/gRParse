#include "excel_serial.h"

#include <cmath>
#include <cstdint>

namespace grparse {
namespace {

// Days since 1970-01-01 of a civil date, and back (Howard Hinnant's
// algorithms), for the Excel serial dates calamine reports.
constexpr int64_t days_from_civil(int64_t year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const auto yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

constexpr void civil_from_days(int64_t z, int64_t* year, unsigned* month,
                               unsigned* day) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  *day = doy - (153 * mp + 2) / 5 + 1;
  *month = mp + (mp < 10 ? 3 : -9);
  *year = y + (*month <= 2);
}

// How far under a second a display still shows that second. A spreadsheet
// rounds the serial to about fifteen digits first, so that depends on how many
// of them the days take. LibreOffice shows the dates with a time of 1942 to
// 1999 with a digit more, in either date system.
double display_leeway(double whole_days) {
  const double days = std::abs(whole_days);
  if (days >= 10000 && days <= 36525) return 4.9e-7;
  double seconds = 4.9e-10;
  for (double left = days; left >= 10; left /= 10) seconds *= 10;
  return seconds;
}

}  // namespace

bool excel_serial_civil(const calamine::v1::ExcelDateTime& serial,
                        ai::pipestream::document::v1::CivilDateTime* when) {
  const int64_t base = serial.is_1904() ? days_from_civil(1904, 1, 1)
                                        : days_from_civil(1899, 12, 30);
  const double whole_days = std::floor(serial.value());
  const double exact_seconds = (serial.value() - whole_days) * 86400.0;
  int64_t days = static_cast<int64_t>(whole_days);
  int64_t seconds = static_cast<int64_t>(std::llround(exact_seconds));
  // A midnight is a whole number, so a time just under one is always a sum, and
  // a display shows that as 23:59 however little is missing.
  const double missing = static_cast<double>(seconds) - exact_seconds;
  const bool cut_off = seconds == 86400 || missing > display_leeway(whole_days);
  // A time that rounds up to midnight is the next day's 00:00:00.
  if (seconds >= 86400) {
    seconds -= 86400;
    ++days;
  }
  int64_t year = 0;
  unsigned month = 0;
  unsigned day = 0;
  civil_from_days(base + days, &year, &month, &day);
  when->set_year(static_cast<int32_t>(year));
  when->set_month(static_cast<int32_t>(month));
  when->set_day(static_cast<int32_t>(day));
  when->set_hour(static_cast<int32_t>((seconds / 3600) % 24));
  when->set_minute(static_cast<int32_t>((seconds / 60) % 60));
  when->set_second(static_cast<int32_t>(seconds % 60));
  return cut_off;
}

}  // namespace grparse
