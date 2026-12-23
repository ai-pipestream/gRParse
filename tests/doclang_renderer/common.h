#pragma once

// What the doclang cases share: a rendered body, and a doclang archive unzipped.

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include <miniz.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/document_render.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace doclang_renderer_test {

namespace docv1 = ai::pipestream::document::v1;

using grparse::DoclangOptions;
using grparse::render_dclx;
using grparse::render_doclang;
using grparse_test::add_cell;
using grparse_test::add_code;
using grparse_test::add_group;
using grparse_test::add_heading;
using grparse_test::add_owned_group;
using grparse_test::add_owned_text;
using grparse_test::add_page;
using grparse_test::add_paragraph;
using grparse_test::add_picture;
using grparse_test::add_prov;
using grparse_test::add_table;
using grparse_test::add_text;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

inline const std::string kRoot = "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">\n";

inline DoclangOptions with_mode(DoclangOptions::ImageMode mode) {
  DoclangOptions options;
  options.image_mode = mode;
  return options;
}

// Everything between the root element's tags, so a case states the elements
// it expects and nothing else.  The vocabulary cases state picture uris, so
// they render in the mode that writes the existing one.
inline std::string body_of(const docv1::Document& document) {
  const std::string doclang =
      render_doclang(document, with_mode(DoclangOptions::ImageMode::kReferenced));
  require(doclang.starts_with(kRoot), "the export must open the DocLang root:\n" + doclang);
  require(doclang.ends_with("</doclang>"), "the export must close its root:\n" + doclang);
  const std::size_t tail = std::string("</doclang>").size();
  return doclang.substr(kRoot.size(), doclang.size() - kRoot.size() - tail);
}

// The archive's members by name, in the order the central directory lists
// them (`names`).
struct Archive {
  std::vector<std::string> names;
  std::map<std::string, std::string> members;
};

inline Archive unzip(const std::string& bytes) {
  mz_zip_archive zip{};
  require(mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0) != 0,
          "the archive must be a readable ZIP");
  Archive archive;
  const mz_uint count = mz_zip_reader_get_num_files(&zip);
  for (mz_uint index = 0; index < count; ++index) {
    mz_zip_archive_file_stat stat;
    require(mz_zip_reader_file_stat(&zip, index, &stat) != 0, "member stat");
    size_t size = 0;
    void* data = mz_zip_reader_extract_to_heap(&zip, index, &size, 0);
    require(data != nullptr, std::string("member must inflate: ") + stat.m_filename);
    archive.names.emplace_back(stat.m_filename);
    archive.members[stat.m_filename] = std::string(static_cast<const char*>(data), size);
    mz_free(data);
  }
  mz_zip_reader_end(&zip);
  return archive;
}

}  // namespace doclang_renderer_test
