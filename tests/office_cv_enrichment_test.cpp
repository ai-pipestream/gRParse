#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse/base64.h"
#include "grparse/office_cv_enrichment.h"
#include "support/check.h"
#include "support/drawn_page.h"

namespace docv1 = ai::pipestream::document::v1;
namespace fs = std::filesystem;

namespace {

// The committed fixture encodes this payload (see tests/data/qr_code.png).
constexpr const char* kQrPayload = "https://github.com/krickert/gRParse/e3";

using grparse_test::require;
using grparse_test::require_equal;
using namespace grparse_test::raster_page;

// A detector that reports two figures per page in a different order on
// every call, the way a real detector's output order is not stable.
class AlternatingTwoFigureDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat& image) override {
    grparse::LayoutRegion upper;
    upper.label = "picture";
    upper.confidence = 0.9F;
    upper.left = 10;
    upper.top = 10;
    upper.right = image.cols / 2;
    upper.bottom = image.rows / 2;
    grparse::LayoutRegion lower;
    lower.label = "picture";
    lower.confidence = 0.8F;
    lower.left = 10;
    lower.top = image.rows / 2 + 20;
    lower.right = image.cols - 1;
    lower.bottom = image.rows - 1;
    grparse::LayoutRegion text;
    text.label = "text";
    text.left = 0;
    text.top = 0;
    text.right = 5;
    text.bottom = 5;
    ++calls;
    if (calls % 2 == 0) return {lower, text, upper};
    return {upper, lower, text};
  }
  int calls = 0;
};

// A deterministic detector so the hybrid leg proves out without any model:
// it reports one figure region covering the whole raster.
class WholePageFigureDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat& image) override {
    ++calls;
    grparse::LayoutRegion region;
    region.label = "picture";
    region.confidence = 0.9F;
    region.right = image.cols - 1;
    region.bottom = image.rows - 1;
    return {region};
  }
  int calls = 0;
};

class FixedClassifier final : public grparse::FigureClassifierBase {
 public:
  std::vector<grparse::FigureClass> classify(const cv::Mat&) override {
    return {{"qr_code", 0.99F}, {"bar_chart", 0.01F}};
  }
};

std::string qr_page_data_uri() {
  const char* data_dir = std::getenv("GRPARSE_TEST_DATA_DIR");
  const fs::path image_path =
      fs::path(data_dir == nullptr ? "tests/data" : data_dir) / "qr_code.png";
  const cv::Mat image = cv::imread(image_path.string(), cv::IMREAD_COLOR);
  require(!image.empty(), "QR fixture must load: " + image_path.string());
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png), "fixture re-encodes as PNG");
  return "data:image/png;base64," + grparse::encode_base64(png.data(), png.size());
}

// One office-mapped page: size in twips (the office coordinate space), the
// render as a PNG data URI, exactly what DoclingMapper::on_page_image stores.
docv1::Document office_document_with_qr_page(int width_px, int width_twips) {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  docv1::PageItem& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(width_twips);
  page.mutable_size()->set_height(width_twips);
  docv1::ImageRef* image = page.mutable_image();
  image->set_mimetype("image/png");
  image->mutable_size()->set_width(width_px);
  image->mutable_size()->set_height(width_px);
  image->set_uri(qr_page_data_uri());
  return document;
}

void verify_null_detector_is_a_noop() {
  docv1::Document document = office_document_with_qr_page(222, 2220);
  grparse::enrich_office_document({}, &document);
  require(document.pictures_size() == 0, "no detector, no enrichment");
}

void verify_detected_figure_lands_scaled_classified_and_decoded() {
  // The fixture is 222 px square; a 10x twips page proves the box scaling.
  docv1::Document document = office_document_with_qr_page(222, 2220);
  WholePageFigureDetector detector;
  FixedClassifier classifier;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  enrichment.classifier = &classifier;
  enrichment.barcode_mode = grparse::PageScheduler::BarcodeMode::kClassTriggered;
  grparse::enrich_office_document(enrichment, &document);

  require(detector.calls == 1, "the page render runs through the detector once");
  require(document.pictures_size() == 1, "the figure region becomes one picture");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.self_ref() == "#/pictures/0", "pictures number from the document");
  require(document.body().children_size() == 1 &&
              document.body().children(0).ref() == picture.self_ref(),
          "the picture links into the body");
  require(picture.prov_size() == 1 && picture.prov(0).page_no() == 1,
          "provenance names the page");
  const docv1::BoundingBox& box = picture.prov(0).bbox();
  require(box.l() == 0 && box.r() == (222 - 1) * 10.0 && box.b() == (222 - 1) * 10.0,
          "the box scales from render pixels into the page's twips space");
  require(picture.source_size() == 1 &&
              picture.source(0).collector().collector() == "grparse" &&
              picture.source(0).collector().model() == "layout",
          "the CV leg tags its own source");

  bool classified = false;
  int barcodes = 0;
  bool decoded = false;
  for (const auto& annotation : picture.annotations()) {
    require(!annotation.has_misc(), "no legacy misc-annotation Struct is written");
    if (annotation.has_classification()) {
      classified = annotation.classification().predicted_classes_size() == 2 &&
                   annotation.classification().predicted_classes(0).class_name() == "qr_code";
    }
    if (annotation.has_barcode()) {
      ++barcodes;
      decoded = annotation.barcode().value() == kQrPayload &&
                annotation.barcode().provenance() == "zxing-cpp" &&
                !annotation.barcode().format().empty();
    }
  }
  require(classified, "the classifier's distribution rides the picture");
  require(picture.annotations_size() == 2 && barcodes == 1,
          "the decoded QR is exactly one annotation beside the classification");
  require(decoded, "the class-triggered decode extracts the QR payload on the typed arm");
}

void verify_class_gate_blocks_decode() {
  docv1::Document document = office_document_with_qr_page(222, 2220);
  WholePageFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  // No classifier: class-triggered mode has no class to trigger on.
  enrichment.barcode_mode = grparse::PageScheduler::BarcodeMode::kClassTriggered;
  grparse::enrich_office_document(enrichment, &document);
  require(document.pictures_size() == 1, "the figure still lands");
  for (const auto& annotation : document.pictures(0).annotations()) {
    require(!annotation.has_barcode() && !annotation.has_misc(),
            "no classifier, no class-triggered decode");
  }

  docv1::Document decode_all = office_document_with_qr_page(222, 2220);
  enrichment.barcode_mode = grparse::PageScheduler::BarcodeMode::kAll;
  grparse::enrich_office_document(enrichment, &decode_all);
  const auto& annotations = decode_all.pictures(0).annotations();
  require(annotations.size() == 1 && annotations.Get(0).has_barcode() &&
              annotations.Get(0).barcode().value() == kQrPayload,
          "decode-all mode needs no classifier: the QR is exactly one typed barcode annotation");
}

// One office paragraph on a page, in twips, top-left origin.
void add_paragraph(docv1::Document* document, const std::string& text, int page, double top) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  auto* prov = base->add_prov();
  prov->set_page_no(page);
  auto* box = prov->mutable_bbox();
  box->set_l(0);
  box->set_t(top);
  box->set_r(2220);
  box->set_b(top + 200);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  base->add_source()->mutable_collector()->set_collector("libreoffice");
  document->mutable_body()->add_children()->set_ref(ref);
}

// Two pages with two figures each, paragraphs above, between and below
// them: the pictures arena and the body come out identical however the
// detector orders its output, and each figure sits at its provenance
// position instead of at the end of the body.
void verify_figures_anchor_deterministically() {
  const auto convert = [](grparse::RegionDetector* detector) {
    docv1::Document document = office_document_with_qr_page(222, 2220);
    docv1::PageItem& second = (*document.mutable_pages())[2];
    second = document.pages().at(1);
    second.set_page_no(2);
    // Page 2's paragraphs first in the body to prove page order is by
    // page number, not by map iteration or body order.
    add_paragraph(&document, "p2 top", 2, 0);
    add_paragraph(&document, "p2 bottom", 2, 2000);
    add_paragraph(&document, "p1 top", 1, 0);
    add_paragraph(&document, "p1 middle", 1, 1200);
    add_paragraph(&document, "p1 bottom", 1, 2000);
    grparse::OfficeCvEnrichment enrichment;
    enrichment.detector = detector;
    const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
    require(report.pictures_added == 4 && report.pictures_anchored == 4,
            "four figures, all anchored");
    std::vector<std::string> sequence;
    for (const auto& child : document.body().children()) {
      if (child.ref().starts_with("#/texts/")) {
        sequence.push_back(document.texts(std::stoi(child.ref().substr(8))).text().base().text());
      } else {
        const auto& picture = document.pictures(std::stoi(child.ref().substr(11)));
        sequence.push_back(child.ref() + "@p" + std::to_string(picture.prov(0).page_no()) + ":" +
                           std::to_string(static_cast<int>(picture.prov(0).bbox().t())));
      }
    }
    return sequence;
  };
  AlternatingTwoFigureDetector first;
  AlternatingTwoFigureDetector second;
  second.calls = 1;  // starts on the other order
  const auto a = convert(&first);
  const auto b = convert(&second);
  require(a == b, "the detector's output order does not change the document");
  // Upper figure: 10..111 px -> 100..1110 twips, overlapping the page's
  // first paragraph (0..200) so it follows it; lower figure: 131..221 px ->
  // 1310..2210 twips. On page 1 it overlaps "p1 middle" (1200..1400), which
  // starts above it, so it follows that; on page 2 the paragraph it
  // overlaps, "p2 bottom" (2000..2200), starts well below the figure's top,
  // so the figure reads before it.
  const std::vector<std::string> expected = {
      "p2 top", "#/pictures/2@p2:100", "#/pictures/3@p2:1310", "p2 bottom",
      "p1 top", "#/pictures/0@p1:100", "p1 middle", "#/pictures/1@p1:1310",
      "p1 bottom",
  };
  std::string got;
  for (const auto& entry : a) got += entry + " | ";
  require(a == expected, "figures sit at their provenance positions; got " + got);
}

// A deck: each slide's items sit in that slide's group. A figure found on a
// slide joins that group, among the slide's own items by position, instead
// of trailing the whole slide in the body.
void verify_deck_figures_join_their_slide() {
  docv1::Document document = office_document_with_qr_page(222, 2220);
  docv1::PageItem& second = (*document.mutable_pages())[2];
  second = document.pages().at(1);
  second.set_page_no(2);
  for (int slide = 1; slide <= 2; ++slide) {
    const std::string group_ref = "#/groups/" + std::to_string(document.groups_size());
    docv1::GroupItem* group = document.add_groups();
    group->set_self_ref(group_ref);
    group->mutable_parent()->set_ref("#/body");
    group->set_label(docv1::GROUP_LABEL_SLIDE);
    document.mutable_body()->add_children()->set_ref(group_ref);
    for (const double top : {0.0, 2000.0}) {
      add_paragraph(&document, "s" + std::to_string(slide) + (top == 0.0 ? " title" : " footer"), slide, top);
      // add_paragraph links into the body; move the link into the slide.
      document.mutable_body()->mutable_children()->RemoveLast();
      auto* base = document.mutable_texts(document.texts_size() - 1)->mutable_text()->mutable_base();
      base->mutable_parent()->set_ref(group_ref);
      group->add_children()->set_ref(base->self_ref());
    }
  }
  AlternatingTwoFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
  require(report.pictures_added == 4 && report.pictures_anchored == 4, "four figures, all anchored");
  require(document.body().children_size() == 2, "the body still holds just the two slides");
  for (int slide = 0; slide < 2; ++slide) {
    const docv1::GroupItem& group = document.groups(slide);
    std::vector<std::string> sequence;
    for (const auto& child : group.children()) {
      if (child.ref().starts_with("#/texts/")) {
        sequence.push_back(document.texts(std::stoi(child.ref().substr(8))).text().base().text());
      } else {
        const auto& picture = document.pictures(std::stoi(child.ref().substr(11)));
        require(picture.parent().ref() == group.self_ref(), "a figure's parent is its slide");
        require(picture.prov(0).page_no() == slide + 1, "a figure joins the slide it was found on");
        sequence.push_back("figure@" + std::to_string(static_cast<int>(picture.prov(0).bbox().t())));
      }
    }
    const std::string title = "s" + std::to_string(slide + 1) + " title";
    const std::string footer = "s" + std::to_string(slide + 1) + " footer";
    const std::vector<std::string> expected = {title, "figure@100", "figure@1310", footer};
    std::string got;
    for (const auto& entry : sequence) got += entry + " | ";
    require(sequence == expected, "figures read inside their slide; got " + got);
  }
}

// A detection where the office core already placed a picture is dropped,
// and so is a second detection of the same place on one page.
void verify_detections_dedupe_against_existing_pictures() {
  docv1::Document document = office_document_with_qr_page(222, 2220);
  add_paragraph(&document, "before", 1, 0);
  // The office core's own picture where the upper detection will land:
  // 10..111 px is 100..1110 twips.
  auto* own = document.add_pictures();
  own->set_self_ref("#/pictures/0");
  own->mutable_parent()->set_ref("#/body");
  own->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  auto* prov = own->add_prov();
  prov->set_page_no(1);
  auto* box = prov->mutable_bbox();
  box->set_l(120);
  box->set_t(120);
  box->set_r(1100);
  box->set_b(1100);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  own->add_source()->mutable_collector()->set_collector("libreoffice");
  document.mutable_body()->add_children()->set_ref("#/pictures/0");

  AlternatingTwoFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
  require(report.pictures_deduplicated == 1 && report.pictures_added == 1 && report.pictures_anchored == 1,
          "the upper detection is a duplicate of the office picture, the lower one is new");
  require(document.pictures_size() == 2 && document.pictures(1).prov(0).bbox().t() == 1310,
          "only the lower figure was added");
}

// napierone docx 0094: the detector boxed a native table (with a margin
// around it) as a figure. The table fills most of the box, so no picture
// is added; a detection that only overlaps a table edge is still a figure.
void verify_detections_over_a_native_table_are_dropped() {
  docv1::Document document = office_document_with_qr_page(222, 2220);
  add_paragraph(&document, "before", 1, 0);
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  // Two cell boxes, 160..1050 twips across and down; the upper detection
  // (10..111 px, 100..1110 twips) holds them with a margin.
  for (const auto& [top, bottom] : {std::pair{160, 600}, std::pair{600, 1050}}) {
    auto* prov = table->add_prov();
    prov->set_page_no(1);
    auto* box = prov->mutable_bbox();
    box->set_l(160);
    box->set_t(top);
    box->set_r(1050);
    box->set_b(bottom);
    box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  }
  document.mutable_body()->add_children()->set_ref("#/tables/0");

  AlternatingTwoFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
  require(report.pictures_deduplicated == 1 && report.pictures_added == 1,
          "the detection over the table is dropped, the lower one is added");
  require(document.pictures_size() == 1 && document.pictures(0).prov(0).bbox().t() == 1310,
          "only the lower figure was added");
}

// Two pictures of a group are both placed at the group's anchor, so the
// second one is drawn where the document says there is none. The page shows
// its pixels there; a figure of another size, or another figure of the same
// size, is still new.
void verify_a_picture_drawn_beside_its_anchor_is_known() {
  const cv::Rect anchor(20, 20, 200, 160);
  const cv::Rect beside(260, 20, 200, 160);
  const cv::Rect other(20, 220, 200, 160);
  const cv::Rect larger(20, 400, 300, 160);
  for (const int channels : {3, 4}) {
    docv1::Document document = drawn_page(
        {{chart(1), anchor}, {chart(2), beside}, {chart(3), other}, {chart(4), larger}});
    add_known(png_of(chart(1)), anchor, &document);
    add_known(png_of(chart(2, channels)), anchor, &document);
    // The whole group is boxed too, which finds neither of the two; the
    // detector is a few pixels off at each edge.
    const auto report = enrich_with(
        {{20, 20, 440, 160}, {262, 17, 196, 165}, {20, 20, 200, 160}, other, larger}, &document);
    require_equal(report.pictures_deduplicated, 3, "each known picture is one detection, beside the group");
    require_equal(report.pictures_added, 2, "figures the document does not have are new");
    require_equal(document.pictures(2).prov(0).bbox().t(), 2200.0, "one of the same size");
    require_equal(document.pictures(3).prov(0).bbox().t(), 4000.0, "one of another size");
  }
}

// The detector boxed the document's own picture too narrow, so nothing of its
// size was found at its place. A figure of its size elsewhere is still not it.
void verify_a_figure_of_a_known_pictures_size_is_new() {
  const cv::Rect own(20, 20, 400, 160);
  const cv::Rect figure(20, 300, 400, 160);
  docv1::Document document = drawn_page({{chart(1), own}, {chart(2), figure}});
  add_known(png_of(chart(1)), own, &document);
  const auto report = enrich_with({{20, 20, 360, 160}, figure}, &document);
  require_equal(report.pictures_deduplicated, 1, "the picture at its place is known");
  require_equal(report.pictures_added, 1, "the figure is new");
  require_equal(document.pictures(1).prov(0).bbox().t(), 3000.0, "it is the lower one");
}

// Three boxes with words in them. The word in the last one is all that sets
// two of these diagrams apart.
cv::Mat diagram(const std::string& last) {
  cv::Mat image(320, 400, CV_8UC3, cv::Scalar::all(255));
  const std::string words[] = {"Pump", "Filter", last};
  for (int i = 0; i < 3; ++i) {
    const cv::Rect box(60, 15 + i * 105, 280, 80);
    cv::rectangle(image, box, cv::Scalar(230, 200, 170), -1);
    cv::rectangle(image, box, cv::Scalar::all(40), 3);
    cv::putText(image, words[i], {120, 65 + i * 105}, cv::FONT_HERSHEY_SIMPLEX, 1.2, cv::Scalar::all(0), 3);
  }
  return image;
}

// A new version of a known diagram, with one other word, is a figure of its
// own, and the known one drawn below it is still known.
void verify_a_diagram_with_another_word_is_new() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect upper(20, 20, 200, 160);
  const cv::Rect lower(20, 220, 200, 160);
  docv1::Document document = drawn_page({{diagram("Tank"), upper}, {diagram("Valve"), lower}});
  add_known(png_of(diagram("Valve")), anchor, &document);
  const auto report = enrich_with({upper, lower}, &document);
  require(report.pictures_deduplicated == 1 && report.pictures_added == 1, "one is known and one is new");
  require_equal(document.pictures(1).prov(0).bbox().t(), 200.0, "the upper one is new");
}

// The same chart with one other value is a figure of its own.
void verify_a_chart_with_another_value_is_new() {
  const cv::Rect anchor(20, 20, 200, 160);
  const cv::Rect figure(300, 20, 200, 160);
  cv::Mat changed = chart(1);
  cv::rectangle(changed, {5, 0, 38, 320}, cv::Scalar::all(255), -1);
  cv::rectangle(changed, {5, 100, 38, 220}, cv::Scalar(120, 60, 20), -1);
  docv1::Document document = drawn_page({{changed, figure}});
  add_known(png_of(chart(1)), anchor, &document);
  require_equal(enrich_with({figure}, &document).pictures_added, 1, "the chart with another value is added");
}

// A changed copy of a moved picture is a figure of its own: with another bar
// it is told by its pixels. With one digit changed it is not, and then both
// stay, because the document has one such picture and the page two.
void verify_a_changed_copy_of_a_moved_picture_stays() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect upper(20, 20, 200, 160);
  const cv::Rect lower(20, 220, 200, 160);
  const auto labeled = [](const std::string& label) {
    cv::Mat image = chart(1);
    cv::putText(image, label, {250, 30}, cv::FONT_HERSHEY_SIMPLEX, 0.7, cv::Scalar::all(60), 1);
    return image;
  };
  cv::Mat bar = labeled("72.4");
  cv::rectangle(bar, {5, 60, 38, 260}, cv::Scalar(0, 192, 255), -1);
  for (const auto& [copy, known] : {std::pair{bar, 1}, std::pair{labeled("12.4"), 0}}) {
    docv1::Document document = drawn_page({{labeled("72.4"), upper}, {copy, lower}});
    add_known(png_of(labeled("72.4")), anchor, &document);
    const auto report = enrich_with({upper, lower}, &document);
    require_equal(report.pictures_deduplicated, known, "the moved picture is known where it can be told");
    require_equal(document.pictures(document.pictures_size() - 1).prov(0).bbox().t(), 2200.0,
                  "the changed copy is added");
  }
  // A group's pictures are all placed at its corner, so the chart that is drawn
  // there is taken for the one listed first. It counts as a chart all the same.
  docv1::Document group = drawn_page({{labeled("72.4"), upper}, {labeled("12.4"), lower}});
  add_known(png_of(chart(2)), upper, &group);
  add_known(png_of(labeled("72.4")), upper, &group);
  require_equal(enrich_with({upper, lower}, &group).pictures_added, 1, "the changed copy is added");
  // A chart with a mark over it at its own place is still drawn there, and one
  // that is boxed too narrow at its place is too. A changed copy elsewhere is
  // one drawing more than the document has.
  const cv::Rect own_place(300, 20, 200, 160);
  cv::Mat marked = labeled("72.4");
  cv::circle(marked, {200, 160}, 60, cv::Scalar(0, 0, 200), 8);
  docv1::Document ringed =
      drawn_page({{marked, own_place}, {labeled("72.4"), upper}, {labeled("12.4"), lower}});
  add_known(png_of(labeled("72.4")), own_place, &ringed);
  add_known(png_of(labeled("72.4")), anchor, &ringed);
  require_equal(enrich_with({own_place, upper, lower}, &ringed).pictures_added, 2,
                "the copy beside a marked chart is added");
  docv1::Document narrow = drawn_page({{labeled("72.4"), own_place}, {labeled("12.4"), lower}});
  add_known(png_of(labeled("72.4")), own_place, &narrow);
  require_equal(enrich_with({{315, 20, 170, 160}, lower}, &narrow).pictures_added, 1,
                "the copy of a chart that is boxed too narrow is added");
  // Two such pictures at one place are one drawing there, and the other one is
  // the one drawn elsewhere.
  docv1::Document stacked = drawn_page({{chart(1), own_place}, {chart(1), lower}});
  add_known(png_of(chart(1)), own_place, &stacked);
  add_known(png_of(chart(1)), own_place, &stacked);
  require_equal(enrich_with({{315, 20, 170, 160}, lower}, &stacked).pictures_deduplicated, 2,
                "both are known");
  // Drawn twice, and in the document twice: both are known.
  docv1::Document document = drawn_page({{chart(1), upper}, {chart(1), lower}});
  add_known(png_of(chart(1)), anchor, &document);
  add_known(png_of(chart(1)), anchor, &document);
  require_equal(enrich_with({upper, lower}, &document).pictures_deduplicated, 2, "both are known");
}

// A line drawn along the very edge of a copy changes it too.
void verify_a_copy_with_a_line_at_its_edge_is_new() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect figure(20, 20, 200, 160);
  for (const cv::Rect line : {cv::Rect(0, 0, 400, 4), cv::Rect(396, 0, 4, 320)}) {
    cv::Mat changed = chart(1);
    cv::rectangle(changed, line, cv::Scalar::all(0), -1);
    docv1::Document document = drawn_page({{changed, figure}});
    add_known(png_of(chart(1)), anchor, &document);
    require_equal(enrich_with({figure}, &document).pictures_added, 1, "the copy with a line is added");
  }
}

// A copy in another color of the same gray is another figure.
void verify_a_recolored_copy_is_new() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect figure(20, 20, 200, 160);
  const auto colored = [](const cv::Scalar& color) {
    cv::Mat image = chart(1);
    image.setTo(color, image != cv::Scalar::all(255));
    return image;
  };
  const cv::Mat green = colored({71, 173, 112});
  // The whole picture in another tint of the same gray.
  cv::Mat tinted = green * 0.7;
  tinted += cv::Scalar(52, 0, -20);
  for (const auto& [shown, added] :
       {std::pair{green, 0}, std::pair{colored({49, 125, 237}), 1}, std::pair{tinted, 1}}) {
    docv1::Document document = drawn_page({{shown, figure}});
    add_known(png_of(green), anchor, &document);
    require_equal(enrich_with({figure}, &document).pictures_added, added, "only the recolored copy is added");
  }
  // Shown in gray or washed out the picture is drawn too: a changed copy is one more.
  const cv::Rect lower(20, 220, 200, 160);
  cv::Mat picture = green.clone();
  picture.colRange(100, 400) += cv::Scalar::all(60);
  cv::Mat changed = picture.clone();
  cv::rectangle(changed, {250, 20, 12, 12}, cv::Scalar::all(250), -1);
  for (const int wash : {0, 90}) {
    cv::Mat gray;
    cv::cvtColor(picture, gray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(gray + wash, gray, cv::COLOR_GRAY2BGR);
    docv1::Document document = drawn_page({{gray, figure}, {changed, lower}});
    add_known(png_of(picture), anchor, &document);
    require_equal(enrich_with({figure, lower}, &document).pictures_added, 2, "the copy is added");
  }
  // The same chart in another color is no second drawing of this one.
  cv::Mat other;
  cv::cvtColor(picture, other, cv::COLOR_BGR2RGB);
  docv1::Document two = drawn_page({{picture, figure}, {changed, lower}});
  for (const cv::Mat& known : {picture, other}) add_known(png_of(known), anchor, &two);
  require_equal(enrich_with({figure, lower}, &two).pictures_added, 2, "the copy beside another color is added");
  // With a frame the picture is a larger figure, and drawn all the same.
  const cv::Rect frame(280, 20, 224, 184);
  docv1::Document framed = drawn_page({{cv::Mat::zeros(184, 224, CV_8UC3), frame}, {picture, {292, 32, 200, 160}}, {changed, lower}});
  add_known(png_of(picture), anchor, &framed);
  require_equal(enrich_with({frame, lower}, &framed).pictures_added, 2, "the copy beside a framed picture is added");
}

// Reading pictures takes time as well: past a page's share of it the figures
// stay, also one that a later picture would have been found to be.
void verify_reading_many_large_pictures_ends() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect figure(20, 20, 200, 160);
  docv1::Document document = drawn_page({{chart(1), figure}});
  cv::Mat large;
  cv::resize(chart(2), large, {2000, 1600});
  const std::string other = png_of(large);
  for (int i = 0; i < 60; ++i) add_known(other, anchor, &document);
  add_known(png_of(chart(1)), anchor, &document);
  require_equal(enrich_with({figure}, &document).pictures_added, 1, "the figure stays");
}

// A page of photos as a camera takes them is within that share.
void verify_a_page_of_large_photos_is_known() {
  const cv::Rect anchor(20, 20, 120, 96);
  std::vector<Drawn> drawings;
  std::vector<cv::Rect> boxes;
  std::vector<std::string> photos;
  for (int i = 0; i < 9; ++i) {
    boxes.emplace_back(20 + i % 3 * 180, 20 + i / 3 * 180, 120, 96);
    drawings.push_back({chart(i + 1), boxes.back()});
    cv::Mat large;
    cv::resize(chart(i + 1), large, {5400, 4320});
    std::vector<unsigned char> jpeg;
    require(cv::imencode(".jpg", large, jpeg), "the photo encodes as JPEG");
    photos.emplace_back(jpeg.begin(), jpeg.end());
    // Turned a quarter by its tag, which the page does not follow.
    constexpr char kTurned[] =
        "\xFF\xE1\x00\x22" "Exif\0\0MM\0*\0\0\0\x08\0\x01\x01\x12\0\x03\0\0\0\x01\0\x06\0\0\0\0\0\0";
    if (i % 2 == 1) photos.back().insert(2, kTurned, 36);
  }
  docv1::Document document = drawn_page(drawings);
  for (const std::string& photo : photos) add_known(photo, anchor, &document);
  require_equal(enrich_with(boxes, &document).pictures_added, 0, "each photo is known");
}

// What shows through a transparent picture is the page's own color.
void verify_a_transparent_picture_on_a_dark_page_is_known() {
  const cv::Rect anchor(20, 20, 200, 160);
  const cv::Rect beside(300, 20, 200, 160);
  cv::Mat dark(320, 400, CV_8UC3, cv::Scalar::all(25));
  cv::Mat picture = chart(2, 4);
  for (int y = 0; y < picture.rows; ++y) {
    for (int x = 0; x < picture.cols; ++x) {
      if (picture.at<cv::Vec4b>(y, x)[3] == 0) continue;
      picture.at<cv::Vec4b>(y, x) = cv::Vec4b(120, 120, 120, 255);
      dark.at<cv::Vec3b>(y, x) = cv::Vec3b(120, 120, 120);
    }
  }
  docv1::Document document = drawn_page({{cv::Mat(10, 10, CV_8UC3, cv::Scalar::all(25)), {0, 0, 600, 600}},
                                         {dark, beside}});
  add_known(png_of(picture), anchor, &document);
  require_equal(enrich_with({beside}, &document).pictures_deduplicated, 1, "the picture on dark paper is known");
}

// A slide's pictures are placed where they are drawn, so a second drawing of
// one is a second picture.
void verify_a_slide_picture_is_known_at_its_place_only() {
  const cv::Rect left(20, 20, 200, 160);
  const cv::Rect right(320, 20, 200, 160);
  docv1::Document document = drawn_page({{chart(1), right}});
  auto* slide = document.add_groups();
  slide->set_self_ref("#/groups/0");
  slide->mutable_parent()->set_ref("#/body");
  slide->set_label(docv1::GROUP_LABEL_SLIDE);
  add_known(png_of(chart(1)), left, &document);
  document.mutable_pictures(0)->mutable_parent()->set_ref("#/groups/0");
  document.mutable_body()->clear_children();
  document.mutable_body()->add_children()->set_ref("#/groups/0");
  slide->add_children()->set_ref("#/pictures/0");
  require_equal(enrich_with({right}, &document).pictures_added, 1, "the drawing on the right is added");
}

// Of two known pictures of one size, each detection is the one it shows,
// whichever comes first in the document.
void verify_each_moved_picture_is_matched_to_its_own_pixels() {
  const cv::Rect anchor(380, 420, 200, 160);
  const cv::Rect first(20, 20, 200, 160);
  const cv::Rect second(20, 220, 200, 160);
  docv1::Document document = drawn_page({{chart(1), first}, {chart(2), second}});
  add_known(png_of(chart(2)), anchor, &document);
  add_known(png_of(chart(1)), anchor, &document);
  const auto report = enrich_with({first, second}, &document);
  require_equal(report.pictures_deduplicated, 2, "both are known");
  require_equal(report.pictures_added, 0, "nothing is new");
}

// A picture whose image says nothing about what the page shows (cut off, of
// one color, absent) takes no figure away.
void verify_a_picture_that_cannot_be_compared_takes_no_figure_away() {
  const std::string whole = png_of(chart(1));
  const cv::Rect figure(20, 300, 200, 160);
  for (const std::string& bytes :
       {whole.substr(0, 60), png_of(cv::Mat(80, 100, CV_8UC3, cv::Scalar::all(255))), std::string()}) {
    docv1::Document document = drawn_page({{chart(1), figure}});
    add_known(bytes, {20, 20, 200, 160}, &document);
    require_equal(enrich_with({figure}, &document).pictures_added, 1, "the figure is new");
  }
}

// A column of formulas boxed as one figure is no picture, however far apart
// they stand; a diagram with a formula in one of its boxes is, even one that
// is no taller than the formula.
void verify_detections_over_formulas_are_dropped() {
  const cv::Mat glyphs(20, 20, CV_8UC3, cv::Scalar::all(0));
  std::vector<cv::Rect> formulas = {{100, 20, 60, 20}, {100, 80, 40, 20}, {100, 140, 80, 20}, {60, 320, 40, 20}};
  std::vector<Drawn> drawings;
  for (const cv::Rect& formula : formulas) drawings.push_back({glyphs, formula});
  // The number of an equation, and the boxes of the diagram.
  drawings.push_back({glyphs, {200, 24, 12, 12}});
  for (const int x : {140, 260, 380}) drawings.push_back({glyphs, {x, 312, 80, 36}});
  docv1::Document document = drawn_page(drawings);
  for (const cv::Rect& formula : formulas) add_formula(formula, &document);
  const auto report = enrich_with({{95, 15, 120, 150}, {50, 312, 420, 36}}, &document);
  require(report.pictures_deduplicated == 1 && report.pictures_added == 1,
          "the column of formulas is dropped, the diagram with one in it stays");
  require_equal(document.pictures(0).prov(0).bbox().t(), 3120.0, "the diagram was added");

  // Boxes in pale fills and without lines are drawn all the same. A formula
  // without height at the edge of the detection covers nothing.
  const cv::Rect pale(40, 100, 400, 60);
  cv::Mat boxes(60, 400, CV_8UC3, cv::Scalar::all(255));
  boxes(cv::Rect(0, 0, 180, 60)).setTo(cv::Scalar(0xF6, 0xEA, 0xDE));
  boxes(cv::Rect(220, 0, 180, 60)).setTo(cv::Scalar(0xCC, 0xF2, 0xFF));
  docv1::Document light = drawn_page({{boxes, pale}, {glyphs, {60, 110, 100, 40}}});
  for (const cv::Rect& formula : {cv::Rect(60, 110, 100, 40), cv::Rect(300, 160, 40, 0)}) add_formula(formula, &light);
  require_equal(enrich_with({pale}, &light).pictures_added, 1, "the pale diagram was added");

  // A diagram in thin lines has little ink beside its formula.
  const cv::Rect thin(50, 312, 140, 36);
  const auto beside = [&](const cv::Mat& shapes, const cv::Rect& formula) {
    docv1::Document drawn = drawn_page({{shapes, thin}, {glyphs, formula}});
    add_formula(formula, &drawn);
    return enrich_with({thin}, &drawn).pictures_added;
  };
  const cv::Rect formula(60, 320, 40, 20);
  cv::Mat apart(36, 140, CV_8UC3, cv::Scalar::all(255));
  for (const int x : {65, 100}) cv::rectangle(apart, {x, 8, 20, 20}, cv::Scalar::all(0));
  cv::Mat joined = apart.clone();
  cv::line(joined, {50, 18}, {65, 18}, cv::Scalar::all(0));
  cv::line(joined, {84, 18}, {100, 18}, cv::Scalar::all(0));
  require_equal(beside(joined, formula), 1, "the diagram in thin lines was added");
  require_equal(beside(apart, formula), 1, "the boxes beside a formula were added");

  // A line through the whole detection is a table's rule, not a diagram. A frame
  // is one, also when the detection ends at it.
  cv::Mat ruled(36, 140, CV_8UC3, cv::Scalar::all(255));
  cv::line(ruled, {0, 2}, {139, 2}, cv::Scalar::all(0));
  require_equal(beside(ruled, formula), 0, "the formula under a rule is dropped");
  ruled.setTo(cv::Scalar::all(255));
  cv::rectangle(ruled, {0, 0, 140, 36}, cv::Scalar::all(0));
  require_equal(beside(ruled, {70, 318, 90, 24}), 1, "the framed diagram was added");
  // The strip of paper beside a dark paragraph is no frame.
  cv::Mat shaded(36, 140, CV_8UC3, cv::Scalar(0x64, 0x38, 0x1F));
  shaded.col(139).setTo(cv::Scalar::all(255));
  require_equal(beside(shaded, formula), 0, "the formula in a dark paragraph is dropped");
  // An arrow that runs through the whole detection is no rule either.
  cv::Mat arrow(36, 140, CV_8UC3, cv::Scalar::all(255));
  for (const cv::Point from : {cv::Point(0, 18), cv::Point(130, 10), cv::Point(130, 26)}) {
    cv::line(arrow, from, {139, 18}, cv::Scalar::all(0));
  }
  require_equal(beside(arrow, formula), 1, "the formula with an arrow was added");
  // Nor is a step plot.
  cv::Mat steps(36, 140, CV_8UC3, cv::Scalar::all(255));
  cv::polylines(steps, std::vector<cv::Point>{{0, 2}, {120, 2}, {120, 33}, {139, 33}}, false,
                cv::Scalar::all(0));
  require_equal(beside(steps, formula), 1, "the formula with a step plot was added");
  // One that comes back to where it started, and one that ends inside.
  for (const std::vector<cv::Point>& line :
       {std::vector<cv::Point>{{0, 2}, {60, 2}, {60, 12}, {100, 12}, {100, 2}, {139, 2}},
        std::vector<cv::Point>{{0, 2}, {60, 2}, {60, 12}, {110, 12}}}) {
    cv::Mat pulse(36, 140, CV_8UC3, cv::Scalar::all(255));
    cv::polylines(pulse, line, false, cv::Scalar::all(0));
    require_equal(beside(pulse, formula), 1, "the formula with a step plot of two steps was added");
  }

  // A box that the detection ends at on two sides is one, a table's column is not.
  cv::Mat boxed(36, 140, CV_8UC3, cv::Scalar::all(255));
  cv::rectangle(boxed, {0, 0, 60, 35}, cv::Scalar::all(0));
  require_equal(beside(boxed, formula), 1, "the box around a formula was added");
  boxed.setTo(cv::Scalar::all(255));
  for (const int x : {0, 60}) cv::line(boxed, {x, 2}, {x, 35}, cv::Scalar::all(0));
  cv::line(boxed, {0, 2}, {60, 2}, cv::Scalar::all(0));
  require_equal(beside(boxed, formula), 0, "the formula in a table's column is dropped");
  // A frame whose sides stop at a gap, below or on the right.
  for (const std::vector<cv::Point>& line :
       {std::vector<cv::Point>{{5, 34}, {0, 34}, {0, 0}, {60, 0}, {60, 28}},
        std::vector<cv::Point>{{60, 5}, {60, 0}, {0, 0}, {0, 35}, {54, 35}}}) {
    boxed.setTo(cv::Scalar::all(255));
    cv::polylines(boxed, line, false, cv::Scalar::all(0));
    require_equal(beside(boxed, formula), 1, "the open box around a formula was added");
  }
  // The axes of a plot, also when one ends right below a formula or beside it.
  boxed.setTo(cv::Scalar::all(255));
  cv::polylines(boxed, std::vector<cv::Point>{{0, 0}, {0, 33}, {90, 33}}, false, cv::Scalar::all(0));
  require_equal(beside(boxed, formula), 1, "the axes around a formula were added");
  boxed.setTo(cv::Scalar::all(255));
  cv::polylines(boxed, std::vector<cv::Point>{{0, 0}, {0, 34}, {60, 34}}, false, cv::Scalar::all(0));
  require_equal(beside(boxed, {80, 324, 90, 20}), 1, "the axes with a formula above the end were added");
  boxed.setTo(cv::Scalar::all(255));
  cv::polylines(boxed, std::vector<cv::Point>{{0, 0}, {0, 20}, {60, 20}}, false, cv::Scalar::all(0));
  require_equal(beside(boxed, {113, 320, 60, 20}), 1, "the axes with a formula at the end were added");
  require_equal(beside(boxed, {110, 320, 60, 20}), 1, "the axes that touch a formula were added");

  // So are boxes and lines that are smaller than a tall formula, and lines that
  // go out from it to the corners. The corner of a table is not.
  const cv::Rect wide(50, 100, 400, 200);
  const cv::Rect matrix(170, 110, 160, 180);
  const auto around = [&](const std::vector<std::pair<cv::Point, cv::Point>>& lines) {
    cv::Mat shapes(200, 400, CV_8UC3, cv::Scalar::all(255));
    for (const auto& [from, to] : lines) cv::line(shapes, from, to, cv::Scalar::all(0));
    docv1::Document drawn = drawn_page({{shapes, wide}, {glyphs, matrix}});
    add_formula(matrix, &drawn);
    return enrich_with({wide}, &drawn).pictures_added;
  };
  require_equal(around({{{20, 100}, {90, 100}}, {{310, 100}, {380, 100}}}), 1, "arrows beside a matrix");
  // A box at the detection's edge with a short arrow to the matrix, and a frame
  // that is open at the bottom.
  require_equal(around({{{282, 100}, {310, 100}}, {{310, 80}, {399, 80}}, {{310, 120}, {399, 120}}, {{310, 80}, {310, 120}}, {{399, 80}, {399, 120}}}), 1,
                "a box beside a matrix");
  require_equal(around({{{20, 3}, {380, 3}}, {{20, 3}, {20, 190}}, {{380, 3}, {380, 190}}}), 1, "an open frame");
  require_equal(around({{{0, 60}, {200, 100}}, {{200, 100}, {399, 60}}}), 1, "lines out of a matrix");
  require_equal(around({{{40, 1}, {40, 199}}, {{40, 1}, {399, 1}}}), 0, "the corner of a table");
  // Two lines with one between them stop inside; a table's rule that is close to
  // the matrix goes on behind it.
  require_equal(around({{{0, 0}, {0, 190}}, {{90, 0}, {90, 190}}, {{0, 100}, {90, 100}}}), 1, "lines joined halfway");
  require_equal(around({{{0, 7}, {0, 199}}, {{0, 7}, {399, 7}}}), 0, "a rule of a table close to the matrix");
}

// A PNG whose header states `width` x `height` pixels and nothing after it:
// enough for the pixel cap to read, not enough to decode.
std::string png_header_only(uint32_t width, uint32_t height) {
  std::string png("\x89PNG\r\n\x1a\n", 8);
  png += std::string("\0\0\0\x0d", 4) + "IHDR";
  for (const uint32_t value : {width, height}) {
    for (int shift = 24; shift >= 0; shift -= 8) png.push_back(static_cast<char>(value >> shift));
  }
  png += std::string("\x08\x02\0\0\0", 5);
  return png;
}

std::string png_data_uri(const std::string& bytes) {
  return "data:image/png;base64," + grparse::encode_base64(bytes.data(), bytes.size());
}

// A page with no render is skipped and says nothing: there was nothing to
// read. A page whose render is there but cannot be read is skipped too,
// and that is a loss the caller is told about, with the page it is about.
void verify_pages_without_usable_images_are_skipped() {
  WholePageFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;

  docv1::Document no_image;
  (*no_image.mutable_pages())[1].set_page_no(1);
  const grparse::OfficeCvReport nothing = grparse::enrich_office_document(enrichment, &no_image);
  require(no_image.pictures_size() == 0 && detector.calls == 0,
          "a page without an image is skipped");
  require(nothing.warnings.empty() && nothing.pages_unreadable == 0,
          "a page without a render is not a warning");

  struct Unreadable {
    const char* what;
    std::string uri;
  };
  const Unreadable cases[] = {
      {"a render that is not base64", "data:image/png;base64,not-base64!"},
      {"a render over the pixel cap", png_data_uri(png_header_only(100000, 100000))},
      {"a render that does not decode", png_data_uri(png_header_only(64, 64))},
      {"a render that is not an inline PNG", "https://example.test/slide-1.png"},
  };
  for (const Unreadable& one : cases) {
    docv1::Document document = office_document_with_qr_page(222, 2220);
    (*document.mutable_pages())[1].mutable_image()->set_uri(one.uri);
    const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
    require(document.pictures_size() == 0,
            std::string(one.what) + " is skipped, not fatal");
    require_equal(report.pages_unreadable, 1,
                  std::string(one.what) + " counts as one unreadable page");
    require_equal(report.warnings.size(), size_t{1},
                  std::string(one.what) + " raises one warning");
    const grparse::Warning& warning = report.warnings[0];
    require(warning.code == docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE &&
                warning.page_no == std::optional<int32_t>(1) && !warning.message.empty(),
            std::string(one.what) + " is typed PAGE_RENDER_UNREADABLE on page 1: " +
                warning.message);
  }

  // A render that decodes on a page that states no size: a box found on it
  // has no page coordinates to convert to, so the page is not searched. That
  // is the same loss as a render that does not decode, and is told the same
  // way.
  for (const bool sized_zero : {false, true}) {
    docv1::Document unsized = office_document_with_qr_page(222, 2220);
    docv1::PageItem& page = (*unsized.mutable_pages())[1];
    if (sized_zero) {
      page.mutable_size()->set_width(0);
    } else {
      page.clear_size();
    }
    const int calls_before = detector.calls;
    const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &unsized);
    require(unsized.pictures_size() == 0 && detector.calls == calls_before,
            "a render on a page with no size is not searched");
    require_equal(report.pages_unreadable, 1,
                  "a render on a page with no size counts as one page not read");
    require_equal(report.warnings.size(), size_t{1},
                  "a render on a page with no size raises one warning");
    require(report.warnings[0].code == docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE &&
                report.warnings[0].page_no == std::optional<int32_t>(1),
            "and the warning is typed and names the page: " + report.warnings[0].message);
  }

  // Beside readable pages, only the unreadable one is named, and the others
  // are still read.
  docv1::Document mixed = office_document_with_qr_page(222, 2220);
  (*mixed.mutable_pages())[2] = mixed.pages().at(1);
  (*mixed.mutable_pages())[2].set_page_no(2);
  (*mixed.mutable_pages())[2].mutable_image()->set_uri(png_data_uri(png_header_only(64, 64)));
  (*mixed.mutable_pages())[3] = mixed.pages().at(1);
  (*mixed.mutable_pages())[3].set_page_no(3);
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &mixed);
  require(report.pictures_added == 2 && report.pages_unreadable == 1 &&
              report.warnings.size() == 1 &&
              report.warnings[0].page_no == std::optional<int32_t>(2),
          "the unreadable page among readable ones is the one named");
}

// A producer that holds the render's bytes puts them in ImageRef.data, not
// in a data: URI. The page is read all the same.
void verify_a_render_in_the_data_field_is_read() {
  WholePageFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  docv1::Document document = office_document_with_qr_page(222, 2220);
  docv1::ImageRef* image = (*document.mutable_pages())[1].mutable_image();
  const std::string prefix = "data:image/png;base64,";
  image->set_data(grparse::decode_base64(image->uri().substr(prefix.size())));
  image->clear_uri();
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
  require(detector.calls == 1, "a render held as bytes reaches the detector");
  require(report.pictures_added == 1 && report.pages_unreadable == 0 && report.warnings.empty(),
          "and its figure is added with nothing reported unreadable");
}

// An oversized group reference in the body does not throw during slide
// detection; it is skipped and figures still land in the body.
void verify_oversized_body_group_ref_is_skipped() {
  WholePageFigureDetector detector;
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  docv1::Document document = office_document_with_qr_page(222, 2220);
  document.mutable_body()->add_children()->set_ref("#/groups/99999999999999999999");
  const grparse::OfficeCvReport report = grparse::enrich_office_document(enrichment, &document);
  require_equal(report.pictures_added, 1, "figure is still added");
  require(document.pictures_size() == 1 && document.pictures(0).parent().ref() == "#/body",
          "figure lands in body when oversized group ref is skipped");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office-cv-enrichment-test", {
      verify_null_detector_is_a_noop,
      verify_detected_figure_lands_scaled_classified_and_decoded,
      verify_class_gate_blocks_decode,
      verify_figures_anchor_deterministically,
      verify_deck_figures_join_their_slide,
      verify_detections_dedupe_against_existing_pictures,
      verify_detections_over_a_native_table_are_dropped,
      verify_a_picture_drawn_beside_its_anchor_is_known,
      verify_a_figure_of_a_known_pictures_size_is_new,
      verify_a_diagram_with_another_word_is_new,
      verify_a_chart_with_another_value_is_new,
      verify_a_changed_copy_of_a_moved_picture_stays,
      verify_a_copy_with_a_line_at_its_edge_is_new,
      verify_a_recolored_copy_is_new,
      verify_reading_many_large_pictures_ends,
      verify_a_page_of_large_photos_is_known,
      verify_a_transparent_picture_on_a_dark_page_is_known,
      verify_a_slide_picture_is_known_at_its_place_only,
      verify_each_moved_picture_is_matched_to_its_own_pixels,
      verify_a_picture_that_cannot_be_compared_takes_no_figure_away,
      verify_detections_over_formulas_are_dropped,
      verify_pages_without_usable_images_are_skipped,
      verify_a_render_in_the_data_field_is_read,
      verify_oversized_body_group_ref_is_skipped,
  });
}
