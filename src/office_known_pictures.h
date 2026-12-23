#pragma once

#include <optional>
#include <vector>

#include <opencv2/core.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/document_geometry.h"

namespace grparse {

// Whether two boxes cover the same place: their overlap is at least half of
// their union, or either holds the other's center.
bool same_place(const TopDownBox& a, const TopDownBox& b);

// The shade of the paper in a gray drawing: the one most of its pixels have.
int paper_shade(const cv::Mat& gray);

// The pictures an office document already has on one page. An office
// picture's size is exact and its place is not always: a floating or grouped
// picture is placed at its anchor, wherever it is drawn. So a detection away
// from every known picture can still be one of them, drawn there.
class OfficeKnownPictures {
 public:
  // `document` must outlive this object and keep its pictures' images.
  OfficeKnownPictures(const ai::pipestream::document::v1::Document& document, int page,
                      double page_height);

  // Whether a known picture is placed where the detection is.
  bool at_place(const TopDownBox& detected);

  // Whether the detection is a known picture that is drawn away from its
  // place: one of the detection's size, with no detection of that size at its
  // place, whose own pixels are what the page shows at the detection. Another
  // figure can have the same size, so the size alone says nothing. A picture
  // whose image cannot be read is not compared, and the detection stays a
  // figure. `twips_per_pixel` takes the raster to the page's space; it and
  // the raster are the same in every call.
  bool drawn_at(const TopDownBox& detected, const cv::Mat& raster, double twips_per_pixel);

 private:
  struct Known {
    TopDownBox box;
    const ai::pipestream::document::v1::PictureItem* picture = nullptr;
    // A detection of its size was found at its place, or it was found
    // elsewhere.
    bool seen = false;
    // Its image in gray, at its size on the render, read when it is first
    // compared.
    bool read = false;
    cv::Mat drawn;
  };
  std::vector<Known> known_;
  // The page's paper, found when the first picture is read.
  std::optional<int> paper_;
};

}  // namespace grparse
