#pragma once

#include <cstddef>
#include <optional>
#include <span>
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

  // Whether a known picture is placed where the detection is. Every detection
  // of the page is asked about before drawn_at.
  bool at_place(const TopDownBox& detected);

  // Which of the page's detections that are at no known place are known
  // pictures that are drawn away from theirs: one of the detection's size, with no
  // detection of that size at its place, whose own pixels are what the page shows at the
  // detection. Another figure can have the same size, so the size alone says
  // nothing, and where more detections look like a picture than there are such
  // pictures, one of them is another figure and none is told to be known.
  // The drawings at known places count there too, for the pictures of a group
  // are all placed at its corner, and which of them is
  // drawn there is not known. A picture whose image cannot be read is not
  // compared, and the detection stays a figure. `twips_per_pixel` takes the
  // raster to the page's space.
  std::vector<bool> drawn_at(std::span<const TopDownBox> detections, const cv::Mat& raster,
                             double twips_per_pixel) const;

 private:
  struct Known {
    TopDownBox box;
    const ai::pipestream::document::v1::PictureItem* picture = nullptr;
    // The detection of its size that was found at its place, in at_places_.
    std::optional<size_t> seen_at;
  };
  std::vector<Known> known_;
  // The detections at known places.
  std::vector<TopDownBox> at_places_;
};

}  // namespace grparse
