#include "html_text.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <string_view>

namespace grparse::lol_html {

namespace lolv1 = lolhtml::v1;

std::string lowercase_ascii(std::string_view input) {
  std::string out(input.size(), '\0');
  for (size_t i = 0; i < input.size(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(input[i])));
  }
  return out;
}

std::string_view trim_ascii(std::string_view input) {
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front())) != 0) {
    input.remove_prefix(1);
  }
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back())) != 0) {
    input.remove_suffix(1);
  }
  return input;
}

std::string_view namespace_uri(lolv1::Namespace ns) {
  switch (ns) {
    case lolv1::NAMESPACE_HTML:
      return "http://www.w3.org/1999/xhtml";
    case lolv1::NAMESPACE_SVG:
      return "http://www.w3.org/2000/svg";
    case lolv1::NAMESPACE_MATHML:
      return "http://www.w3.org/1998/Math/MathML";
    case lolv1::NAMESPACE_UNSPECIFIED:
    default:
      return {};
  }
}

bool is_foreign_namespace(lolv1::Namespace ns) {
  return ns == lolv1::NAMESPACE_SVG || ns == lolv1::NAMESPACE_MATHML;
}

bool is_void_html_element(std::string_view lower_tag) {
  return lower_tag == "area" || lower_tag == "base" || lower_tag == "br" ||
         lower_tag == "col" || lower_tag == "embed" || lower_tag == "hr" ||
         lower_tag == "img" || lower_tag == "input" || lower_tag == "link" ||
         lower_tag == "meta" || lower_tag == "source" || lower_tag == "track" ||
         lower_tag == "wbr";
}

bool is_json_ld_mime(std::string_view type_attr) {
  const size_t semi = type_attr.find(';');
  const std::string_view media_type =
      trim_ascii(semi == std::string_view::npos ? type_attr : type_attr.substr(0, semi));
  return lowercase_ascii(media_type) == "application/ld+json";
}

namespace {

void append_utf8_codepoint(uint32_t cp, std::string* out) {
  if (cp == 0 || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
    cp = 0xFFFDU;
  }
  if (cp <= 0x7FU) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out->push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out->push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out->push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

#include "../html_entities.h"

}  // namespace

std::string decode_html_entities(std::string_view input) {
  static const std::map<std::string_view, std::string_view> named(
      std::begin(kHtmlEntities), std::end(kHtmlEntities));
  static constexpr uint32_t kC1[] = {
      0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021,
      0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x8D, 0x17D, 0x8F,
      0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
      0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size();) {
    if (input[i] != '&') { out.push_back(input[i++]); continue; }
    if (i + 1 < input.size() && input[i + 1] == '#') {
      size_t at = i + 2;
      const bool hex = at < input.size() && (input[at] == 'x' || input[at] == 'X');
      if (hex) ++at;
      const size_t digits = at;
      uint32_t cp = 0;
      while (at < input.size()) {
        const unsigned char ch = static_cast<unsigned char>(input[at]);
        const int value = ch >= '0' && ch <= '9' ? ch - '0'
                          : hex && ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                          : hex && ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (value < 0) break;
        cp = cp <= 0x10FFFFU ? cp * (hex ? 16U : 10U) + static_cast<uint32_t>(value)
                            : 0x110000U;
        ++at;
      }
      if (at != digits) {
        if (at < input.size() && input[at] == ';') ++at;
        if (cp >= 0x80 && cp <= 0x9F) cp = kC1[cp - 0x80];
        append_utf8_codepoint(cp, &out);
        i = at;
        continue;
      }
    } else {
      const size_t available = std::min<size_t>(32, input.size() - i - 1);
      bool found = false;
      for (size_t length = available; length != 0; --length) {
        const auto at = named.find(input.substr(i + 1, length));
        if (at == named.end()) continue;
        out.append(at->second);
        i += length + 1;
        found = true;
        break;
      }
      if (found) continue;
    }
    out.push_back(input[i++]);
  }
  return out;
}

}  // namespace grparse::lol_html
