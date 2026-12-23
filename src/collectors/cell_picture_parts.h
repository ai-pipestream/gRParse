// What the member names of an XLSX package say about pictures inside cells.
#ifndef GRPARSE_COLLECTORS_CELL_PICTURE_PARTS_H
#define GRPARSE_COLLECTORS_CELL_PICTURE_PARTS_H

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include <miniz.h>

namespace grparse {

struct CellPictureParts {
  // Whether the package lists pictures that cells hold. One that does not has
  // no such picture, whatever its cells show.
  bool listed = false;
  // Whether it holds an image that calamine does not read, for its format or
  // for how its name is spelled.
  bool unread_image = false;
};

// Reads the package's directory only, not its members. A package this cannot
// open may hold anything, so it counts as listing pictures.
inline CellPictureParts cell_picture_parts(std::string_view package) {
  // The folder and the formats calamine reads, spelled as it compares them.
  constexpr std::string_view kFolder = "xl/media";
  constexpr std::array<std::string_view, 12> kRead = {
      "emf", "wmf", "pict", "jpeg", "jpg", "png", "dib", "gif", "tiff", "eps", "bmp", "wpg"};
  mz_zip_archive archive{};
  if (!mz_zip_reader_init_mem(&archive, package.data(), package.size(),
                              MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY)) {
    return {.listed = true};
  }
  CellPictureParts parts;
  const mz_uint members = mz_zip_reader_get_num_files(&archive);
  for (mz_uint index = 0; index < members; ++index) {
    // The size counts the terminating zero.
    std::string name(mz_zip_reader_get_filename(&archive, index, nullptr, 0), '\0');
    if (name.empty()) continue;
    mz_zip_reader_get_filename(&archive, index, name.data(), static_cast<mz_uint>(name.size()));
    name.pop_back();
    const std::string_view extension = std::string_view(name).substr(name.rfind('.') + 1);
    const bool readable =
        name.starts_with(kFolder) && std::ranges::find(kRead, extension) != kRead.end();
    std::string lower = name;
    std::ranges::transform(lower, lower.begin(), [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c == '\\' ? '/' : c;
    });
    if (lower.ends_with("/richvaluerel.xml") || lower.ends_with("/rdrichvaluewebimage.xml")) {
      parts.listed = true;
    }
    if (lower.contains("/media/") && !lower.ends_with('/') && !readable) {
      parts.unread_image = true;
    }
  }
  mz_zip_reader_end(&archive);
  return parts;
}

}  // namespace grparse

#endif
