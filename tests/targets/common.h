#pragma once

// The conversion the delivery targets are given, and its exports.

#include <algorithm>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/base64.h"
#include "../../src/targets/bundle.h"
#include "support/check.h"

namespace targets_test {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace targets = grparse::targets;

using grparse_test::require;
using grparse_test::require_equal;

// A one-pixel PNG stands in for a page render: the bundle only ever moves the
// bytes behind a data URI, so their content is irrelevant and their identity
// is not.
inline std::string fake_image(unsigned char seed) {
  std::string png = "\x89PNG\r\n\x1a\n";
  png.append(64, static_cast<char>(seed));
  return png;
}

inline std::string data_uri(const std::string& bytes) {
  return "data:image/png;base64," + grparse::encode_base64(bytes.data(), bytes.size());
}

inline std::string data_uri(const std::string& mimetype, const std::string& bytes) {
  return "data:" + mimetype + ";base64," + grparse::encode_base64(bytes.data(), bytes.size());
}

inline docv1::Document sample_document(const std::string& title) {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.set_version("1.10.0");
  document.set_name("sample.pdf");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_furniture()->set_self_ref("#/furniture");
  document.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);

  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(title);
  document.mutable_body()->add_children()->set_ref("#/texts/0");

  // Two pages inserted back to front: the bundle must order them itself, and
  // a proto map hands them over in hash order.
  for (const int page_no : {2, 1}) {
    auto& page = (*document.mutable_pages())[page_no];
    page.set_page_no(page_no);
    page.mutable_size()->set_width(612);
    page.mutable_size()->set_height(792);
    page.mutable_image()->set_mimetype("image/png");
    page.mutable_image()->set_uri(data_uri(fake_image(static_cast<unsigned char>(page_no))));
  }

  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->set_content_layer(docv1::CONTENT_LAYER_BODY);
  picture->mutable_image()->set_mimetype("image/png");
  picture->mutable_image()->set_uri(data_uri(fake_image(9)));
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  return document;
}

inline parsev1::DocumentExports sample_exports(const docv1::Document& document) {
  parsev1::DocumentExports exports;
  exports.set_text(document.texts(0).text().base().text());
  exports.set_md("# " + document.texts(0).text().base().text());
  return exports;
}

// The response ConvertSource would hold for `document` when its target runs:
// a successful conversion carrying the document and its exports.
inline parsev1::ConvertDocumentResponse sample_conversion(const docv1::Document& document) {
  parsev1::ConvertDocumentResponse converted;
  converted.set_status(parsev1::CONVERSION_STATUS_SUCCESS);
  converted.mutable_document()->set_filename(document.name());
  *converted.mutable_document()->mutable_doc() = document;
  *converted.mutable_document()->mutable_exports() = sample_exports(document);
  return converted;
}

inline std::vector<targets::BundleFile> sample_bundle(const docv1::Document& document) {
  parsev1::TargetResult result;
  return targets::build_bundle(sample_conversion(document), &result);
}

inline const targets::BundleFile& member(const std::vector<targets::BundleFile>& files,
                                  const std::string& path) {
  const auto found = std::ranges::find(files, path, &targets::BundleFile::path);
  require(found != files.end(), "the bundle carries no '" + path + "'");
  return *found;
}

}  // namespace targets_test

