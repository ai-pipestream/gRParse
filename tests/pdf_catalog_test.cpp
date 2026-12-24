// PDF catalog on the CV path: inspector Document fields and links lent onto a
// CV Document, and backend families mapped when the inspector is absent. Which
// words get a link is tested in pdf_links_test.cpp. The fetch runs against an
// in-process fake backend.

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_catalog.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse_test::require;
using grparse_test::require_equal;

namespace {

constexpr double kWidth = 612.0;
constexpr double kHeight = 792.0;

std::chrono::system_clock::time_point soon() {
  return std::chrono::system_clock::now() + std::chrono::seconds(30);
}

docv1::BoundingBox box(double l, double t, double r, double b) {
  docv1::BoundingBox out;
  out.set_l(l);
  out.set_t(t);
  out.set_r(r);
  out.set_b(b);
  out.set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  return out;
}

docv1::Document cv_document() {
  docv1::Document document;
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(kWidth);
  page.mutable_size()->set_height(kHeight);
  page.set_unit("pt");
  auto* text = document.add_texts()->mutable_text()->mutable_base();
  text->set_self_ref("#/texts/0");
  text->set_text("Click here for details");
  text->set_orig("Click here for details");
  auto* prov = text->add_prov();
  prov->set_page_no(1);
  *prov->mutable_bbox() = box(72, 80, 220, 96);
  prov->mutable_charspan()->set_start(0);
  prov->mutable_charspan()->set_end(22);
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

docv1::Document inspector_document() {
  docv1::Document document;
  auto* meta = document.mutable_source_meta();
  meta->set_title("Catalog");
  meta->set_format_version("1.7");
  meta->set_structured(true);
  meta->set_authoring_tool("Writer");
  meta->set_generator("Distiller");
  meta->set_trapped(docv1::TRAPPED_FALSE);
  meta->set_raw_metadata("<x:xmpmeta/>");
  auto* protection = meta->mutable_protection();
  protection->set_encrypted(true);
  protection->set_handler("Standard");
  protection->set_key_bits(128);
  protection->set_opened_without_password(true);
  protection->set_allows_extraction(false);
  protection->set_allows_printing(true);

  auto* outline = document.add_outline();
  outline->set_title("Chapter 1");
  outline->set_level(1);
  outline->set_page_no(1);
  outline->mutable_target()->set_ref("#/pages/1");

  auto* attachment = document.add_attachments();
  attachment->set_id("pdf-embedded-file:notes.txt");
  attachment->set_name("notes.txt");
  attachment->set_media_type("text/plain");
  attachment->set_size_bytes(12);

  auto* anchor = document.add_anchors();
  anchor->set_name("intro");
  anchor->mutable_target()->set_ref("#/pages/1");

  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(kWidth);
  page.mutable_size()->set_height(kHeight);
  page.set_page_label("i");
  page.mutable_media_size()->set_width(630);
  page.mutable_media_size()->set_height(810);
  page.set_user_unit(2.0);

  return document;
}

void inspector_lend_keeps_cv_page_geometry() {
  docv1::Document cv = cv_document();
  cv.mutable_pages()->at(1).mutable_image()->set_mimetype("image/png");
  grparse::lend_pdf_catalog(inspector_document(), {}, &cv);

  require_equal(cv.outline_size(), 1, "outline lent");
  require_equal(cv.outline(0).title(), std::string("Chapter 1"), "outline title");
  require_equal(cv.attachments_size(), 1, "attachments lent");
  require_equal(cv.attachments(0).name(), std::string("notes.txt"), "attachment name");
  require_equal(cv.anchors_size(), 1, "anchors lent");
  require_equal(cv.anchors(0).name(), std::string("intro"), "anchor name");

  require(cv.has_source_meta(), "source_meta lent");
  require_equal(cv.source_meta().format_version(), std::string("1.7"), "format_version");
  require(cv.source_meta().structured(), "structured");
  require_equal(cv.source_meta().authoring_tool(), std::string("Writer"), "authoring_tool");
  require(cv.source_meta().has_protection(), "protection");
  require(cv.source_meta().protection().encrypted(), "encrypted");
  require_equal(cv.source_meta().protection().key_bits(), 128, "key_bits");
  require(!cv.source_meta().protection().allows_extraction(), "extraction denied");
  require(cv.source_meta().trapped() == docv1::TRAPPED_FALSE, "trapped");
  require_equal(std::string(cv.source_meta().raw_metadata()), std::string("<x:xmpmeta/>"),
                "raw_metadata");

  const auto& page = cv.pages().at(1);
  require_equal(page.page_label(), std::string("i"), "page_label");
  require_equal(page.media_size().width(), 630.0, "media_size width");
  require_equal(page.user_unit(), 2.0, "user_unit");
  require_equal(page.size().width(), kWidth, "CV size kept");
  require_equal(page.image().mimetype(), std::string("image/png"), "CV image kept");
  require_equal(page.page_no(), 1, "CV page_no kept");
}

void a_sheet_turns_with_its_page() {
  docv1::Document shown = cv_document();
  shown.mutable_pages()->at(1).mutable_quality()->set_rotation_degrees(270);
  docv1::Document cv = shown;
  cv.mutable_pages()->at(1).clear_unit();
  grparse::lend_pdf_catalog(inspector_document(), {}, &cv);
  require_equal(cv.pages().at(1).media_size().width(), 810.0, "the sheet's height is its width");
  require_equal(cv.pages().at(1).media_size().height(), 630.0, "and its width its height");

  // A page in points was read as the file shows it. The rotation it states is the
  // one the file shows it with, and the sheet has that already.
  grparse::lend_pdf_catalog(inspector_document(), {}, &shown);
  require_equal(shown.pages().at(1).media_size().width(), 630.0, "the sheet as it is shown");
  require_equal(shown.pages().at(1).media_size().height(), 810.0, "and its height");
}

void inspector_lend_does_not_clobber_cv_meta() {
  docv1::Document cv = cv_document();
  cv.mutable_source_meta()->set_title("CV title");
  grparse::lend_pdf_catalog(inspector_document(), {}, &cv);
  require_equal(cv.source_meta().title(), std::string("CV title"), "CV title kept");
  require_equal(cv.source_meta().format_version(), std::string("1.7"),
                "unset format_version filled");
}

void inspector_links_are_lent_with_the_rest() {
  docv1::Document cv = cv_document();
  grparse::PdfHyperlinkRegion link;
  link.page_no = 1;
  link.bbox = box(70, 78, 140, 100);
  link.uri = "https://example.invalid/doc";
  grparse::lend_pdf_catalog(inspector_document(), {link}, &cv);
  const auto* base = grparse::text_base_of(cv.texts(0));
  require(base != nullptr && base->spans_size() == 1, "one hyperlink span");
  require_equal(base->spans(0).hyperlink(), link.uri, "InlineSpan.hyperlink");
  require_equal(base->spans(0).range().start(), 0, "the span starts at \"Click here\"");
  require_equal(base->spans(0).range().end(), 10, "and ends with it");
}

void backend_families_map_onto_typed_fields() {
  pdfv1::DocMeta meta;
  meta.set_title("Backend");
  meta.set_author("Ada");
  meta.set_creator("Writer");
  meta.set_producer("Distiller");
  meta.set_pdf_version("1.7");
  meta.set_tagged(true);
  meta.set_trapped("False");
  meta.set_xmp_xml("<x:xmpmeta/>");
  meta.set_created_raw("D:20200101");

  pdfv1::EncryptionInfo encryption;
  encryption.set_filter("Standard");
  encryption.set_key_length_bits(128);
  encryption.set_can_copy(false);
  encryption.set_can_print(true);

  pdfv1::OutlineNode root;
  root.set_title("Chapter 1");
  root.mutable_destination()->set_page_index(0);
  google::protobuf::RepeatedPtrField<pdfv1::OutlineNode> outline;
  *outline.Add() = root;

  pdfv1::AttachmentMeta attachment;
  attachment.set_name("notes.txt");
  attachment.set_mime_type("text/plain");
  attachment.set_size_bytes(12);

  pdfv1::PageInfo info;
  info.set_page_index(0);
  info.set_width_pts(kWidth);
  info.set_height_pts(kHeight);
  info.mutable_media_box()->set_x1(630);
  info.mutable_media_box()->set_y1(810);
  info.mutable_crop_box()->set_x1(kWidth);
  info.mutable_crop_box()->set_y1(kHeight);
  pdfv1::PageInfo turned = info;
  turned.set_page_index(1);
  turned.set_rotation_degrees(90);
  std::map<uint32_t, pdfv1::PageInfo> pages{{0, info}, {1, turned}};

  pdfv1::Hyperlink external;
  external.mutable_bbox()->set_x0(72);
  external.mutable_bbox()->set_y0(696);
  external.mutable_bbox()->set_x1(160);
  external.mutable_bbox()->set_y1(712);
  external.set_uri("https://example.invalid/doc");
  pdfv1::Hyperlink internal;
  internal.mutable_bbox()->set_x0(140);
  internal.mutable_bbox()->set_y0(696);
  internal.mutable_bbox()->set_x1(220);
  internal.mutable_bbox()->set_y1(712);
  internal.mutable_destination()->set_page_index(0);
  std::map<uint32_t, std::vector<pdfv1::Hyperlink>> links{{0, {external, internal}}};

  const grparse::PdfCatalog catalog = grparse::catalog_from_backend_families(
      &meta, &encryption, outline, {attachment}, pages, links);

  require(catalog.source_meta.has_value(), "backend DocumentMeta");
  require_equal(catalog.source_meta->format_version(), std::string("1.7"), "pdf_version");
  require(catalog.source_meta->structured(), "tagged");
  require_equal(catalog.source_meta->authoring_tool(), std::string("Writer"), "creator");
  require_equal(catalog.source_meta->generator(), std::string("Distiller"), "producer");
  require(catalog.source_meta->trapped() == docv1::TRAPPED_FALSE, "trapped False");
  require(catalog.source_meta->has_protection(), "encryption mapped");
  require(catalog.source_meta->protection().encrypted(), "encrypted");
  require_equal(catalog.source_meta->protection().handler(), std::string("Standard"),
                "handler");
  require(!catalog.source_meta->protection().allows_extraction(), "can_copy");
  require(catalog.source_meta->protection().allows_printing(), "can_print");
  require_equal(catalog.outline.size(), size_t{1}, "outline mapped");
  require_equal(catalog.outline[0].title(), std::string("Chapter 1"), "outline title");
  require_equal(catalog.outline[0].page_no(), 1, "outline page");
  require_equal(catalog.attachments.size(), size_t{1}, "attachment mapped");
  require_equal(catalog.attachments[0].id(), std::string("pdf-embedded-file:notes.txt"),
                "attachment id");
  require(catalog.pages.contains(1), "page catalog");
  require(catalog.pages.at(1).media_size.has_value(), "media_size when media != crop");
  require_equal(catalog.pages.at(1).media_size->width(), 630.0, "the width of the sheet");
  require_equal(catalog.pages.at(2).media_size->width(), 810.0, "a turned sheet on its side");
  require_equal(catalog.pages.at(2).media_size->height(), 630.0, "and as high as it was wide");
  require_equal(catalog.hyperlinks.size(), size_t{2}, "hyperlinks mapped");

  docv1::Document cv = cv_document();
  grparse::apply_pdf_catalog(catalog, &cv);
  require_equal(cv.outline_size(), 1, "outline applied");
  require_equal(cv.attachments_size(), 1, "attachments applied");
  require(cv.source_meta().has_protection(), "protection applied");
  require(cv.pages().at(1).has_media_size(), "media_size applied");
  const auto* base = grparse::text_base_of(cv.texts(0));
  require(base != nullptr && base->spans_size() >= 1, "backend hyperlink joined");
  bool external_found = false;
  bool internal_found = false;
  for (const auto& span : base->spans()) {
    if (span.hyperlink() == "https://example.invalid/doc") external_found = true;
    if (span.has_target() && span.target().ref() == "#/pages/1") internal_found = true;
  }
  require(external_found, "external InlineSpan.hyperlink");
  require(internal_found, "internal InlineSpan.target");
}

void fake_backend_round_trip() {
  grparse_test::ScopedPdfBackend scoped;
  const std::string bytes = "%PDF-catalog";
  grparse_test::FakePdfPage page = grparse_test::text_page({"Click here for details"});
  pdfv1::Hyperlink link;
  link.mutable_bbox()->set_x0(72);
  link.mutable_bbox()->set_y0(page.height_pts - 72.0 - 5.0);
  link.mutable_bbox()->set_x1(72.0 + 14.4 * 22.0);
  link.mutable_bbox()->set_y1(page.height_pts - 72.0 + 19.0);
  link.set_uri("https://example.invalid/doc");
  page.hyperlinks.push_back(link);
  scoped.backend().add_document(bytes, {page});

  grparse_test::FakePdfCatalog catalog;
  catalog.meta.emplace();
  catalog.meta->set_title("Backend");
  catalog.meta->set_creator("Writer");
  catalog.meta->set_pdf_version("1.7");
  catalog.meta->set_tagged(true);
  catalog.meta->set_trapped("Unknown");
  catalog.encryption.emplace();
  catalog.encryption->set_filter("Standard");
  catalog.encryption->set_key_length_bits(40);
  catalog.encryption->set_can_copy(true);
  catalog.encryption->set_can_print(false);
  pdfv1::OutlineNode node;
  node.set_title("Intro");
  node.mutable_destination()->set_page_index(0);
  catalog.outline.push_back(node);
  pdfv1::AttachmentMeta file;
  file.set_name("a.bin");
  file.set_mime_type("application/octet-stream");
  file.set_size_bytes(4);
  catalog.attachments.push_back(file);
  scoped.backend().add_catalog(bytes, catalog);

  const auto fetch = grparse::fetch_pdf_catalog(bytes, scoped.target(), soon());
  require(fetch.ok, fetch.error.empty() ? "catalog fetch" : fetch.error);
  require(fetch.catalog.source_meta.has_value(), "fetched DocumentMeta");
  require_equal(fetch.catalog.source_meta->format_version(), std::string("1.7"),
                "fetched version");
  require(fetch.catalog.source_meta->trapped() == docv1::TRAPPED_UNKNOWN, "fetched trapped");
  require(fetch.catalog.source_meta->has_protection(), "fetched protection");
  require_equal(fetch.catalog.outline.size(), size_t{1}, "fetched outline");
  require_equal(fetch.catalog.attachments.size(), size_t{1}, "fetched attachments");
  require_equal(fetch.catalog.hyperlinks.size(), size_t{1}, "fetched hyperlinks");

  docv1::Document cv = cv_document();
  auto warnings =
      grparse::apply_pdf_catalog_from_backend(bytes, soon(), &cv);
  require(warnings.empty(), "configured backend answered");
  require_equal(cv.outline(0).title(), std::string("Intro"), "round-trip outline");
  require_equal(cv.attachments(0).name(), std::string("a.bin"), "round-trip attachment");
  require_equal(cv.source_meta().authoring_tool(), std::string("Writer"),
                "round-trip authoring_tool");
  require(cv.source_meta().protection().encrypted(), "round-trip protection");
}

void page_data_takes_label_and_links() {
  parsev1::PageData page;
  page.set_page_number(1);
  page.mutable_page_meta()->set_page_no(1);
  page.mutable_page_meta()->mutable_size()->set_width(kWidth);
  page.mutable_page_meta()->mutable_size()->set_height(kHeight);
  auto* text = page.add_texts()->mutable_text()->mutable_base();
  text->set_text("Click here for details");
  auto* prov = text->add_prov();
  prov->set_page_no(1);
  *prov->mutable_bbox() = box(72, 80, 220, 96);
  prov->mutable_charspan()->set_start(0);
  prov->mutable_charspan()->set_end(22);

  grparse::PdfCatalog catalog;
  grparse::PdfPageCatalog page_catalog;
  page_catalog.page_no = 1;
  page_catalog.page_label = "ii";
  page_catalog.user_unit = 1.5;
  catalog.pages[1] = page_catalog;
  grparse::PdfHyperlinkRegion region;
  region.page_no = 1;
  region.bbox = box(70, 78, 230, 100);
  region.uri = "https://example.invalid/page";
  catalog.hyperlinks.push_back(region);

  grparse::apply_pdf_catalog_to_page(catalog, &page);
  require_equal(page.page_meta().page_label(), std::string("ii"), "stream page_label");
  require_equal(page.page_meta().user_unit(), 1.5, "stream user_unit");
  const auto* base = grparse::text_base_of(page.texts(0));
  require(base != nullptr && base->spans_size() >= 1, "stream hyperlink span");
  require_equal(base->spans(0).hyperlink(), std::string("https://example.invalid/page"),
                "stream InlineSpan.hyperlink");
}

// What pages lack that went out with one catalog, when another comes: each
// thing it states of them that the first did not. The size of a page places its
// links and is nothing the page lacks.
void a_catalog_adds_what_another_leaves_open() {
  using State = void (*)(grparse::PdfCatalog*);
  static const docv1::BoundingBox kPlace = box(10, 10, 30, 20);
  const std::vector<std::pair<std::string, State>> states = {
      {"a link",
       [](grparse::PdfCatalog* catalog) {
         catalog->hyperlinks.push_back({.page_no = 2, .bbox = kPlace, .uri = "https://a.invalid/"});
       }},
      {"a link to a page",
       [](grparse::PdfCatalog* catalog) {
         catalog->hyperlinks.push_back(
             {.page_no = 2, .bbox = kPlace, .uri = {}, .dest_page_no = 3});
       }},
      {"a label", [](grparse::PdfCatalog* catalog) { catalog->pages[2].page_label = "ii"; }},
      {"a MediaBox size",
       [](grparse::PdfCatalog* catalog) { catalog->pages[2].media_size.emplace(); }},
      {"a user unit", [](grparse::PdfCatalog* catalog) { catalog->pages[2].user_unit = 2; }},
  };
  grparse::PdfCatalog plain;
  plain.source_meta.emplace().set_title("a title");
  for (const int page_no : {1, 2, 3}) {
    plain.pages[page_no].page_no = page_no;
    plain.pages[page_no].size.emplace().set_width(kWidth);
  }
  using grparse::adds_to_pages;
  require(!adds_to_pages(plain, {}, 1, 3), "sizes and a title add nothing to a page");
  for (const auto& [what, state] : states) {
    grparse::PdfCatalog catalog = plain;
    state(&catalog);
    grparse::PdfCatalog all_but_it = plain;
    for (const auto& [other, other_state] : states) {
      if (other != what) other_state(&all_but_it);
    }
    require(adds_to_pages(catalog, {}, 1, 2), what + " adds to page 2");
    require(adds_to_pages(catalog, all_but_it, 2, 3), what + " adds to all that others state");
    require(!adds_to_pages(catalog, catalog, 1, 3), what + " adds nothing when it is known");
    require(!adds_to_pages(plain, catalog, 1, 3), what + " is missing, which adds nothing");
    require(!adds_to_pages(catalog, {}, 1, 1), what + " adds nothing to the page before");
    require(!adds_to_pages(catalog, {}, 3, 3), what + " adds nothing to the page after");
    require(!adds_to_pages(catalog, {}, 1, 0), what + " adds nothing where no page is");
  }

  grparse::PdfCatalog one = plain;
  states.front().second(&one);
  grparse::PdfCatalog elsewhere = one;
  elsewhere.hyperlinks.front().bbox.set_r(40);
  require(!adds_to_pages(elsewhere, one, 1, 3), "a rectangle that was read in another way");
  grparse::PdfCatalog two = one;
  two.hyperlinks.push_back(one.hyperlinks.front());
  require(adds_to_pages(two, one, 1, 3), "a second link to the same place adds something");
  require(!adds_to_pages(one, two, 1, 3), "one of two adds nothing");
  grparse::PdfCatalog on_page_3 = one;
  on_page_3.hyperlinks.front().page_no = 3;
  require(adds_to_pages(on_page_3, one, 1, 3), "and so does the same link on another page");

  grparse::PdfCatalog other_address = one;
  other_address.hyperlinks.front().uri = "https://b.invalid/";
  require(adds_to_pages(other_address, one, 1, 3), "and one to another address");
  grparse::PdfCatalog to_page_3 = plain;
  states[1].second(&to_page_3);
  grparse::PdfCatalog to_page_1 = to_page_3;
  to_page_1.hyperlinks.front().dest_page_no = 1;
  require(adds_to_pages(to_page_1, to_page_3, 1, 3), "and one to another page");
  grparse::PdfCatalog both = one;
  both.hyperlinks.push_back(other_address.hyperlinks.front());
  grparse::PdfCatalog both_the_other_way = both;
  std::ranges::reverse(both_the_other_way.hyperlinks);
  require(!adds_to_pages(both, both_the_other_way, 1, 3) &&
              !adds_to_pages(both_the_other_way, both, 1, 3),
          "the same links in another order add nothing");

  // No page can be told of a link that leads nowhere or that no word can be in.
  constexpr double kNoNumber = std::numeric_limits<double>::quiet_NaN();
  constexpr double kNoEnd = std::numeric_limits<double>::infinity();
  std::vector<grparse::PdfHyperlinkRegion> useless(6, one.hyperlinks.front());
  useless[0].uri.clear();
  useless[1].bbox = box(10, 10, 10, 20);
  useless[2].bbox = box(10, 10, 30, 10);
  useless[3].bbox = box(10, 10, kNoNumber, 20);
  useless[4].bbox = box(10, 10, 30, kNoEnd);
  useless[5].bbox = box(10, 10, kNoEnd, 20);
  for (const grparse::PdfHyperlinkRegion& link : useless) {
    grparse::PdfCatalog with_it = plain;
    with_it.hyperlinks.push_back(link);
    require(!adds_to_pages(with_it, plain, 1, 3), "a link that cannot be put adds nothing");
    require(adds_to_pages(one, with_it, 1, 3), "one that can be put adds something to it");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "pdf-catalog-test", "passed",
      {inspector_lend_keeps_cv_page_geometry, a_sheet_turns_with_its_page,
       inspector_lend_does_not_clobber_cv_meta, inspector_links_are_lent_with_the_rest,
       backend_families_map_onto_typed_fields, fake_backend_round_trip,
       page_data_takes_label_and_links, a_catalog_adds_what_another_leaves_open});
}
