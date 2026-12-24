// A rendered page with images drawn on it, the document's own pictures and
// formulas placed on it, and a detector that reports given boxes. Test-only.
#ifndef GRPARSE_TESTS_SUPPORT_DRAWN_PAGE_H
#define GRPARSE_TESTS_SUPPORT_DRAWN_PAGE_H

#include <string>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse/office_cv_enrichment.h"
#include "support/check.h"

namespace grparse_test::raster_page {

namespace docv1 = ai::pipestream::document::v1;

// A detector that reports the picture boxes it is given, in render pixels.
class FixedDetector final : public grparse::RegionDetector {
 public:
  explicit FixedDetector(std::vector<cv::Rect> boxes) : boxes_(std::move(boxes)) {}
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    std::vector<grparse::LayoutRegion> regions;
    for (const cv::Rect& box : boxes_) {
      grparse::LayoutRegion region;
      region.label = "picture";
      region.left = box.x;
      region.top = box.y;
      region.right = box.x + box.width;
      region.bottom = box.y + box.height;
      regions.push_back(region);
    }
    return regions;
  }

 private:
  std::vector<cv::Rect> boxes_;
};

inline void place(int left, int top, int width, int height,
           google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov) {
  docv1::ProvenanceItem* entry = prov->Add();
  entry->set_page_no(1);
  entry->mutable_bbox()->set_l(left);
  entry->mutable_bbox()->set_t(top);
  entry->mutable_bbox()->set_r(left + width);
  entry->mutable_bbox()->set_b(top + height);
  entry->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
}

inline std::string png_of(const cv::Mat& image) {
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png), "the image encodes as PNG");
  return std::string(png.begin(), png.end());
}

// A chart of bars, another one for each seed. `channels` 4 leaves the paper
// transparent, with black behind it.
inline cv::Mat chart(int seed, int channels = 3) {
  cv::Mat image(320, 400, channels == 4 ? CV_8UC4 : CV_8UC3,
                channels == 4 ? cv::Scalar(0, 0, 0, 0) : cv::Scalar::all(255));
  for (int bar = 0; bar < 8; ++bar) {
    const int height = 40 + (bar * 97 + seed * 61 + bar * seed * 37) % 260;
    cv::rectangle(image, {bar * 50 + 5, 320 - height, 38, height}, cv::Scalar(120, 60, 20, 255), -1);
  }
  return image;
}

// One white page of 600x600 pixels and 6000x6000 twips, with the images drawn
// at the boxes.
struct Drawn {
  cv::Mat image;
  cv::Rect box;
};
inline docv1::Document drawn_page(const std::vector<Drawn>& drawings) {
  cv::Mat paper(600, 600, CV_8UC3, cv::Scalar::all(255));
  for (const Drawn& drawn : drawings) {
    cv::Mat scaled;
    cv::resize(drawn.image, scaled, drawn.box.size(), 0, 0, cv::INTER_AREA);
    scaled.copyTo(paper(drawn.box));
  }
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  docv1::PageItem& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(6000);
  page.mutable_size()->set_height(6000);
  page.mutable_image()->set_mimetype("image/png");
  page.mutable_image()->set_data(png_of(paper));
  return document;
}

// A picture of the document, placed at the box in render pixels.
inline void add_known(const std::string& bytes, const cv::Rect& box, docv1::Document* document) {
  auto* own = document->add_pictures();
  own->set_self_ref("#/pictures/" + std::to_string(document->pictures_size() - 1));
  own->mutable_parent()->set_ref("#/body");
  own->mutable_image()->set_mimetype("image/png");
  own->mutable_image()->set_data(bytes);
  place(box.x * 10, box.y * 10, box.width * 10, box.height * 10, own->mutable_prov());
  document->mutable_body()->add_children()->set_ref(own->self_ref());
}

inline grparse::OfficeCvReport enrich_with(std::vector<cv::Rect> detections, docv1::Document* document) {
  FixedDetector detector(std::move(detections));
  grparse::OfficeCvEnrichment enrichment;
  enrichment.detector = &detector;
  return grparse::enrich_office_document(enrichment, document);
}

inline void add_formula(const cv::Rect& formula, docv1::Document* document) {
  auto* base = document->add_texts()->mutable_formula()->mutable_base();
  base->set_self_ref("#/texts/" + std::to_string(document->texts_size() - 1));
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_FORMULA);
  place(formula.x * 10, formula.y * 10, formula.width * 10, formula.height * 10, base->mutable_prov());
  document->mutable_body()->add_children()->set_ref(base->self_ref());
}

}  // namespace grparse_test::raster_page

#endif  // GRPARSE_TESTS_SUPPORT_DRAWN_PAGE_H
