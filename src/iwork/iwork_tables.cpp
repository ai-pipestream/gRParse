#include "grparse/iwork_tables.h"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>

#include "iwa_stream.h"
#include "iwa_tables.h"
#include "legacy_tables.h"

namespace grparse::iwork {
namespace {

constexpr size_t kMaxLegacyXmlBytes = 100u * 1024u * 1024u;

bool has_modern_index(const ZipContainer& zip) {
  return std::ranges::any_of(
      zip.members(), [](const ZipMemberInfo& m) { return m.name.starts_with("Index/"); });
}

const ZipMemberInfo* find_nested_index_zip(const ZipContainer& zip) {
  const ZipMemberInfo* best = nullptr;
  for (const ZipMemberInfo& m : zip.members()) {
    if (!m.name.ends_with("Index.zip")) continue;
    if (std::ranges::count(m.name, '/') > 1) continue;
    if (best == nullptr || m.name < best->name) best = &m;
  }
  return best;
}

bool read_legacy_index(ZipContainer* zip, const ZipMemberInfo& info, const ArchiveLimits& limits,
                       std::string* xml_out, std::string* error) {
  const size_t limit = std::min(kMaxLegacyXmlBytes, limits.max_total_bytes);
  std::string raw;
  if (!zip->read_member(info, limits.max_file_bytes, &raw, error)) return false;
  if (info.name.ends_with(".gz")) {
    return gunzip_bounded(raw, limit, xml_out, error);
  }
  if (raw.size() > limit) {
    *error = "legacy XML index exceeds max_total_bytes";
    return false;
  }
  *xml_out = std::move(raw);
  return true;
}

}  // namespace

ReadResult read_pages_tables(std::string_view archive_bytes, const ArchiveLimits& limits) {
  ReadResult result;
  ZipContainer zip;
  if (!zip.open(archive_bytes, limits, "Pages", &result.error)) return result;

  if (has_modern_index(zip)) {
    std::map<uint64_t, IwaObject> objects;
    if (!read_iwa_objects(&zip, limits, "Pages", &objects, &result.error)) return result;
    return extract_pages_iwa_tables(objects);
  }

  for (std::string_view member : {"index.xml", "index.xml.gz"}) {
    if (const ZipMemberInfo* info = zip.find(member); info != nullptr) {
      std::string xml;
      if (!read_legacy_index(&zip, *info, limits, &xml, &result.error)) return result;
      return extract_pages_legacy_xml_tables(xml);
    }
  }

  result.error = "ZIP container has neither Index/*.iwa nor index.xml[.gz] for Pages";
  return result;
}

ReadResult read_keynote_tables(std::string_view archive_bytes, const ArchiveLimits& limits) {
  ReadResult result;
  ZipContainer zip;
  if (!zip.open(archive_bytes, limits, "Keynote", &result.error)) return result;

  if (has_modern_index(zip)) {
    std::map<uint64_t, IwaObject> objects;
    if (!read_iwa_objects(&zip, limits, "Keynote", &objects, &result.error)) return result;
    return extract_keynote_iwa_tables(objects);
  }

  if (const ZipMemberInfo* nested = find_nested_index_zip(zip); nested != nullptr) {
    std::string nested_bytes;
    if (!zip.read_member(*nested, limits.max_file_bytes, &nested_bytes, &result.error)) {
      return result;
    }
    ZipContainer inner;
    if (!inner.open(nested_bytes, limits, "Keynote", &result.error)) return result;
    std::map<uint64_t, IwaObject> objects;
    if (!read_iwa_objects(&inner, limits, "Keynote", &objects, &result.error)) return result;
    return extract_keynote_iwa_tables(objects);
  }

  for (std::string_view member : {"index.apxl", "index.apxl.gz"}) {
    if (const ZipMemberInfo* info = zip.find(member); info != nullptr) {
      std::string xml;
      if (!read_legacy_index(&zip, *info, limits, &xml, &result.error)) return result;
      return extract_keynote_legacy_xml_tables(xml);
    }
  }

  result.error =
      "ZIP container has neither Index/*.iwa, Index.zip, nor index.apxl[.gz] for Keynote";
  return result;
}

}  // namespace grparse::iwork
