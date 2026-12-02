#include "cell_format.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace docv1 = ai::pipestream::document::v1;

namespace grparse::iwork {
namespace {

constexpr int kDecimal128Bias = 6176;
// 2001-01-01 00:00:00 relative to 1970-01-01 00:00:00 (31 years, 8 leap days).
constexpr int64_t kAppleEpochUnixSeconds = 978307200LL;
constexpr int64_t kMicrosPerSecond = 1'000'000LL;
constexpr int64_t kSecondsPerDay = 86'400LL;
constexpr int64_t kMaxTimedeltaDays = 999'999'999LL;

std::string uint128_digits(unsigned __int128 value) {
  if (value == 0) return "0";
  std::string rev;
  rev.reserve(39);
  while (value > 0) {
    rev.push_back(static_cast<char>('0' + static_cast<unsigned>(value % 10)));
    value /= 10;
  }
  std::ranges::reverse(rev);
  return rev;
}

void normalize_decimal(bool* negative, std::string* digits, int* exponent) {
  size_t first_nonzero = digits->find_first_not_of('0');
  if (first_nonzero == std::string::npos) {
    *negative = false;
    *digits = "0";
    *exponent = 0;
    return;
  }
  if (first_nonzero > 0) digits->erase(0, first_nonzero);
  while (digits->size() > 1 && digits->back() == '0') {
    digits->pop_back();
    ++(*exponent);
  }
}

std::string format_normalized_decimal(bool negative, std::string_view digits, int exponent) {
  if (digits == "0") return "0";
  std::string out;
  if (negative) out.push_back('-');
  const int digits_len = static_cast<int>(digits.size());
  const int point = digits_len + exponent;
  if (point >= digits_len) {
    out.append(digits);
    out.append(static_cast<size_t>(point - digits_len), '0');
  } else if (point > 0) {
    out.append(digits.substr(0, static_cast<size_t>(point)));
    out.push_back('.');
    out.append(digits.substr(static_cast<size_t>(point)));
  } else {
    out.append("0.");
    out.append(static_cast<size_t>(-point), '0');
    out.append(digits);
  }
  return out;
}

// Formats a finite double via its shortest round-tripping decimal (to_chars),
// expanded without scientific notation and without trailing ".0", matching
// Docling's Decimal(repr(value)).normalize():f.
std::string format_shortest_double(double value) {
  if (value == 0.0) return "0";
  char buffer[48];
  const auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec != std::errc()) return std::to_string(value);
  std::string_view repr(buffer, static_cast<size_t>(end - buffer));
  bool negative = false;
  if (!repr.empty() && repr.front() == '-') {
    negative = true;
    repr.remove_prefix(1);
  }
  int exponent = 0;
  const size_t exp_pos = repr.find_first_of("eE");
  if (exp_pos != std::string_view::npos) {
    const std::string_view exp_part = repr.substr(exp_pos + 1);
    const char* exp_begin = exp_part.data();
    if (!exp_part.empty() && exp_part.front() == '+') ++exp_begin;
    std::from_chars(exp_begin, exp_part.data() + exp_part.size(), exponent);
    repr = repr.substr(0, exp_pos);
  }
  std::string digits;
  digits.reserve(repr.size());
  for (size_t i = 0; i < repr.size(); ++i) {
    if (repr[i] == '.') {
      exponent -= static_cast<int>(repr.size() - 1 - i);
    } else {
      digits.push_back(repr[i]);
    }
  }
  normalize_decimal(&negative, &digits, &exponent);
  return format_normalized_decimal(negative, digits, exponent);
}

void floor_div_mod(int64_t dividend, int64_t divisor, int64_t* quotient, int64_t* remainder) {
  *quotient = dividend / divisor;
  *remainder = dividend % divisor;
  if (*remainder < 0) {
    *remainder += divisor;
    --(*quotient);
  }
}

}  // namespace

std::optional<DecodedDecimal128> decode_decimal128(std::string_view bytes) {
  if (bytes.size() != 16) return std::nullopt;
  const auto b15 = static_cast<uint8_t>(bytes[15]);
  const auto b14 = static_cast<uint8_t>(bytes[14]);
  if ((b15 & 0x78u) == 0x78u) return std::nullopt;

  const bool negative = (b15 & 0x80u) != 0;
  int exponent = 0;
  unsigned __int128 coeff = 0;
  if ((b15 & 0x60u) == 0x60u) {
    // IEEE 754-2008 BID large-significand encoding (G0G1 == 11): any value here
    // exceeds 10^34 - 1 and is treated as zero by the standard.
    exponent = static_cast<int>(((static_cast<uint32_t>(b15 & 0x1fu) << 9) |
                                 (static_cast<uint32_t>(b14) << 1) |
                                 (static_cast<uint8_t>(bytes[13]) >> 7))) -
               kDecimal128Bias;
    coeff = 0;
  } else {
    exponent = static_cast<int>((static_cast<uint32_t>(b15 & 0x7fu) << 7) |
                                (static_cast<uint32_t>(b14) >> 1)) -
               kDecimal128Bias;
    coeff = static_cast<unsigned>(b14 & 0x01u);
    for (int i = 13; i >= 0; --i) {
      coeff = (coeff << 8) | static_cast<uint8_t>(bytes[static_cast<size_t>(i)]);
    }
  }

  DecodedDecimal128 out;
  out.negative = negative;
  out.digits = uint128_digits(coeff);
  out.exponent = exponent;
  normalize_decimal(&out.negative, &out.digits, &out.exponent);
  return out;
}

void populate_decimal128_cell(const DecodedDecimal128& value, docv1::TableCell* out) {
  out->set_text(format_normalized_decimal(value.negative, value.digits, value.exponent));
  docv1::ExactDecimal* dec = out->mutable_value()->mutable_decimal();
  if (value.is_zero()) {
    dec->set_unscaled("0");
    dec->set_scale(0);
    return;
  }
  std::string unscaled = value.negative ? "-" + value.digits : value.digits;
  if (value.exponent >= 0 && value.exponent <= 34) {
    unscaled.append(static_cast<size_t>(value.exponent), '0');
    dec->set_unscaled(std::move(unscaled));
    dec->set_scale(0);
  } else {
    dec->set_unscaled(std::move(unscaled));
    dec->set_scale(-value.exponent);
  }
}

bool populate_double_cell(double value, docv1::TableCell* out) {
  if (!std::isfinite(value)) return false;
  out->set_text(format_shortest_double(value));
  out->mutable_value()->set_number(value);
  return true;
}

bool populate_apple_date_cell(double apple_seconds, docv1::TableCell* out) {
  if (!std::isfinite(apple_seconds)) return false;
  constexpr auto kMinDays = std::chrono::sys_days{std::chrono::January / 1 / 1};
  constexpr auto kMaxDays = std::chrono::sys_days{std::chrono::December / 31 / 9999};
  constexpr int64_t kMinUnixSec =
      std::chrono::duration_cast<std::chrono::seconds>(kMinDays.time_since_epoch()).count();
  constexpr int64_t kMaxUnixSec =
      std::chrono::duration_cast<std::chrono::seconds>(kMaxDays.time_since_epoch()).count() +
      (kSecondsPerDay - 1);
  constexpr double kMinAppleUs =
      static_cast<double>(kMinUnixSec - kAppleEpochUnixSeconds) * 1'000'000.0;
  constexpr double kMaxAppleUs =
      static_cast<double>(kMaxUnixSec - kAppleEpochUnixSeconds) * 1'000'000.0 + 999'999.0;

  const double rounded_us = std::nearbyint(apple_seconds * 1'000'000.0);
  if (!(rounded_us >= kMinAppleUs && rounded_us <= kMaxAppleUs)) return false;
  const auto total_us = static_cast<int64_t>(rounded_us);

  int64_t apple_whole_sec = 0;
  int64_t rem_us = 0;
  floor_div_mod(total_us, kMicrosPerSecond, &apple_whole_sec, &rem_us);
  const int64_t unix_sec = apple_whole_sec + kAppleEpochUnixSeconds;

  int64_t days = 0;
  int64_t sec_of_day = 0;
  floor_div_mod(unix_sec, kSecondsPerDay, &days, &sec_of_day);

  const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{days}}};
  const int year = static_cast<int>(ymd.year());
  if (year < 1 || year > 9999) return false;
  const int month = static_cast<int>(static_cast<unsigned>(ymd.month()));
  const int day = static_cast<int>(static_cast<unsigned>(ymd.day()));
  const int hour = static_cast<int>(sec_of_day / 3600);
  const int minute = static_cast<int>((sec_of_day % 3600) / 60);
  const int second = static_cast<int>(sec_of_day % 60);

  char formatted[32];
  std::snprintf(formatted, sizeof(formatted), "%04d-%02d-%02d %02d:%02d:%02d", year, month, day,
                hour, minute, second);
  out->set_text(formatted);

  docv1::CivilDateTime* dt = out->mutable_value()->mutable_datetime();
  dt->set_year(year);
  dt->set_month(month);
  dt->set_day(day);
  dt->set_hour(hour);
  dt->set_minute(minute);
  dt->set_second(second);
  if (rem_us > 0) dt->set_nanos(static_cast<int32_t>(rem_us * 1000));
  return true;
}

void populate_apple_bool_cell(bool checked, docv1::TableCell* out) {
  out->set_text(checked ? "True" : "False");
  out->mutable_value()->set_boolean(checked);
}

std::optional<std::string> format_apple_duration(double seconds) {
  if (!std::isfinite(seconds)) return std::nullopt;
  constexpr double kLimitUs =
      static_cast<double>(kMaxTimedeltaDays) * static_cast<double>(kSecondsPerDay) * 1'000'000.0 +
      static_cast<double>(kSecondsPerDay * kMicrosPerSecond - 1);
  const double rounded_us = std::nearbyint(seconds * 1'000'000.0);
  if (std::fabs(rounded_us) > kLimitUs) return std::nullopt;

  const auto total_us = static_cast<int64_t>(rounded_us);
  int64_t days = 0;
  int64_t rem_us = 0;
  floor_div_mod(total_us, kSecondsPerDay * kMicrosPerSecond, &days, &rem_us);
  if (std::llabs(days) > kMaxTimedeltaDays) return std::nullopt;

  const int64_t sec_of_day = rem_us / kMicrosPerSecond;
  const int64_t us = rem_us % kMicrosPerSecond;
  const int hour = static_cast<int>(sec_of_day / 3600);
  const int minute = static_cast<int>((sec_of_day % 3600) / 60);
  const int second = static_cast<int>(sec_of_day % 60);

  std::string out;
  if (days != 0) {
    out += std::to_string(days);
    out += (std::llabs(days) == 1) ? " day, " : " days, ";
  }
  char hms[32];
  if (us != 0) {
    std::snprintf(hms, sizeof(hms), "%d:%02d:%02d.%06lld", hour, minute, second,
                  static_cast<long long>(us));
  } else {
    std::snprintf(hms, sizeof(hms), "%d:%02d:%02d", hour, minute, second);
  }
  out += hms;
  return out;
}

std::string strip_object_replacement(std::string_view text) {
  constexpr std::string_view kObjReplacement = "\xEF\xBF\xBC";  // U+FFFC
  std::string cleaned;
  cleaned.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t found = text.find(kObjReplacement, pos);
    if (found == std::string_view::npos) {
      cleaned.append(text.substr(pos));
      break;
    }
    cleaned.append(text.substr(pos, found - pos));
    pos = found + kObjReplacement.size();
  }
  return cleaned;
}

}  // namespace grparse::iwork
