#include "grparse/office_cv_enrichment.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "grparse/barcode_decoder.h"
#include "grparse/image_ref.h"
#include "grparse/document_geometry.h"
#include "grparse/document_reading_order.h"
#include "grparse/in_memory_document.h"
#include "grparse/region_geometry.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

constexpr size_t kMaxDecodeWorkers = 8;

// What became of one page's render on its way back to pixels. `unreadable`
// is empty when the page had no render (nothing to read) or the render
// decoded; otherwise it says why the render that was there could not be
// read, and `raster` is empty.
struct PageRender {
  cv::Mat raster;
  std::string unreadable;
};

// The mapped page image back as pixels.
PageRender decode_page_image(const docv1::PageItem& page) {
  // A render is the page image's own bytes (ImageRef.data, or a data: URI
  // from a producer that still spells them that way) or there is none.
  HeldImage held = held_image(page.image());
  switch (held.hold) {
    case ImageHold::kNothing:
      return {};
    case ImageHold::kReference:
      return {{}, "is a reference, not an image held in the document"};
    case ImageHold::kUndecodable:
      return {{}, "is not valid base64"};
    case ImageHold::kBytes:
      break;
  }
  const std::string& bytes = held.bytes;
  // The collector's PNG is held to the raster input's pixel cap before
  // any decoder allocates for it.
  if (bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !encoded_image_within_pixel_cap(bytes)) {
    return {{}, "states no readable size or is over the pixel cap (GRPARSE_MAX_IMAGE_PIXELS)"};
  }
  const cv::Mat buffer(1, static_cast<int>(bytes.size()), CV_8UC1,
                       const_cast<char*>(bytes.data()));
  cv::Mat raster = cv::imdecode(buffer, cv::IMREAD_COLOR);
  if (raster.empty()) return {{}, "does not decode as an image"};
  return {std::move(raster), {}};
}

bool barcode_class(const LayoutRegion& region) {
  if (region.figure_classes.empty()) return false;
  const std::string& top = region.figure_classes.front().label;
  return top == "bar_code" || top == "qr_code";
}

void add_collector_source(const std::string& model, std::optional<float> confidence,
                          google::protobuf::RepeatedPtrField<docv1::SourceType>* source) {
  auto* collector = source->Add()->mutable_collector();
  collector->set_collector("grparse");
  collector->set_model(model);
  if (confidence.has_value()) collector->set_confidence(*confidence);
}

struct OfficeCvCounters {
  std::atomic<uint64_t> pictures_added{0};
  std::atomic<uint64_t> pictures_anchored{0};
};

OfficeCvCounters& counters() {
  static OfficeCvCounters instance;
  return instance;
}

// Two picture boxes cover the same place when their overlap is at least
// half of their union or either holds the other's center.
constexpr double kDuplicateIou = 0.5;

bool same_place(const TopDownBox& a, const TopDownBox& b) {
  const double left = std::max(a.left, b.left);
  const double top = std::max(a.top, b.top);
  const double right = std::min(a.right, b.right);
  const double bottom = std::min(a.bottom, b.bottom);
  const double intersection = std::max(0.0, right - left) * std::max(0.0, bottom - top);
  const auto contains_center = [](const TopDownBox& outer, const TopDownBox& inner) {
    const double x = (inner.left + inner.right) / 2;
    const double y = (inner.top + inner.bottom) / 2;
    return x >= outer.left && x <= outer.right && y >= outer.top && y <= outer.bottom;
  };
  if (intersection > 0 && (contains_center(a, b) || contains_center(b, a))) return true;
  const double union_area = a.width() * a.height() + b.width() * b.height() - intersection;
  return union_area > 0 && intersection / union_area >= kDuplicateIou;
}

// The boxes of the pictures the document already places on `page`, in the
// page's own top-down space.
std::vector<TopDownBox> existing_picture_boxes(const docv1::Document& document, int page,
                                               double page_height) {
  std::vector<TopDownBox> boxes;
  for (const auto& picture : document.pictures()) {
    for (const auto& entry : picture.prov()) {
      if (entry.page_no() != page || !entry.has_bbox()) continue;
      boxes.push_back(top_down_box(entry.bbox(), page_height));
    }
  }
  return boxes;
}

// A detection that is mostly one of the document's own tables (the table
// covers at least this share of the detected box) is that table seen as a
// figure: the office core has its cells already.
constexpr double kTableShare = 0.5;

// The box around each table the document places on `page` (the union of
// the table's provenance boxes there), in the page's top-down space.
std::vector<TopDownBox> existing_table_boxes(const docv1::Document& document, int page,
                                             double page_height) {
  std::vector<TopDownBox> boxes;
  for (const auto& table : document.tables()) {
    std::optional<TopDownBox> around;
    for (const auto& entry : table.prov()) {
      if (entry.page_no() != page || !entry.has_bbox()) continue;
      const TopDownBox box = top_down_box(entry.bbox(), page_height);
      if (!around.has_value()) {
        around = box;
        continue;
      }
      around->left = std::min(around->left, box.left);
      around->top = std::min(around->top, box.top);
      around->right = std::max(around->right, box.right);
      around->bottom = std::max(around->bottom, box.bottom);
    }
    if (around.has_value()) boxes.push_back(*around);
  }
  return boxes;
}

bool mostly_table(const TopDownBox& table, const TopDownBox& detected) {
  const double width = std::min(table.right, detected.right) - std::max(table.left, detected.left);
  const double height = std::min(table.bottom, detected.bottom) - std::max(table.top, detected.top);
  const double area = detected.width() * detected.height();
  return width > 0 && height > 0 && area > 0 && width * height >= kTableShare * area;
}

// Detections in page order: top edge, then left, then the far edges, so
// two detectors reporting the same boxes in a different order add the same
// pictures arena.
bool region_before(const LayoutRegion& a, const LayoutRegion& b) {
  if (a.top != b.top) return a.top < b.top;
  if (a.left != b.left) return a.left < b.left;
  if (a.bottom != b.bottom) return a.bottom < b.bottom;
  return a.right < b.right;
}

// One detected picture as a PictureItem, box scaled from render pixels into
// the page's own coordinate space and linked into the body like every other
// mapped item. Returns its reference.
std::string append_figure(const LayoutRegion& region, int page_number, double scale,
                          const std::string& layout_model, const std::string& parent,
                          docv1::Document* document) {
  const std::string ref = "#/pictures/" + std::to_string(document->pictures_size());
  docv1::PictureItem* picture = document->add_pictures();
  picture->set_self_ref(ref);
  picture->mutable_parent()->set_ref(parent);
  picture->set_content_layer(docv1::CONTENT_LAYER_BODY);
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  if (parent.starts_with("#/groups/")) {
    document->mutable_groups(std::stoi(parent.substr(9)))->add_children()->set_ref(ref);
  } else {
    document->mutable_body()->add_children()->set_ref(ref);
  }

  docv1::ProvenanceItem* provenance = picture->add_prov();
  provenance->set_page_no(page_number);
  docv1::BoundingBox* box = provenance->mutable_bbox();
  box->set_l(region.left * scale);
  box->set_t(region.top * scale);
  box->set_r(region.right * scale);
  box->set_b(region.bottom * scale);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  add_collector_source(layout_model, region.confidence, picture->mutable_source());

  if (!region.figure_classes.empty()) {
    auto* classification = picture->add_annotations()->mutable_classification();
    classification->set_provenance("figure-classifier");
    for (const auto& figure_class : region.figure_classes) {
      auto* predicted = classification->add_predicted_classes();
      predicted->set_class_name(figure_class.label);
      predicted->set_confidence(figure_class.confidence);
    }
  }
  // Decoded payloads ride on the typed barcode arm only, as on the CV path.
  for (const auto& barcode : region.barcodes) {
    auto* typed = picture->add_annotations()->mutable_barcode();
    typed->set_format(barcode.format);
    typed->set_value(barcode.text);
    typed->set_provenance("zxing-cpp");
  }
  return ref;
}

}  // namespace

OfficeCvReport enrich_office_document(const OfficeCvEnrichment& enrichment,
                                      docv1::Document* document) {
  OfficeCvReport report;
  if (enrichment.detector == nullptr || document == nullptr) return report;
  // The page map is a hash map; walking it directly numbers the pictures
  // arena in whatever order the map happens to hold, which differs run to
  // run. Page order is the only order a document has.
  std::vector<int> page_numbers;
  page_numbers.reserve(document->pages().size());
  for (const auto& [page_number, _] : document->pages()) page_numbers.push_back(page_number);
  std::ranges::sort(page_numbers);

  std::vector<PageRender> renders(page_numbers.size());
  if (page_numbers.size() == 1) {
    renders[0] = decode_page_image(document->pages().at(page_numbers[0]));
  } else if (page_numbers.size() > 1) {
    std::atomic<size_t> next_slot{0};
    const auto decode_worker = [&] {
      for (;;) {
        const size_t slot = next_slot.fetch_add(1, std::memory_order_relaxed);
        if (slot >= page_numbers.size()) break;
        renders[slot] = decode_page_image(document->pages().at(page_numbers[slot]));
      }
    };
    const size_t worker_count = std::min(page_numbers.size(), kMaxDecodeWorkers);
    std::vector<std::thread> workers;
    workers.reserve(worker_count - 1);
    for (size_t w = 1; w < worker_count; ++w) {
      workers.emplace_back(decode_worker);
    }
    decode_worker();
    for (auto& worker : workers) worker.join();
  }

  // A deck's items sit in one group per slide, in slide order; a figure
  // found on a slide belongs in that slide's group, read among its items,
  // not after the whole slide in the body.
  std::vector<std::string> slide_groups;
  for (const auto& child : document->body().children()) {
    if (!child.ref().starts_with("#/groups/")) continue;
    const int index = std::stoi(child.ref().substr(9));
    if (index < document->groups_size() &&
        document->groups(index).label() == docv1::GROUP_LABEL_SLIDE) {
      slide_groups.push_back(child.ref());
    }
  }
  const bool deck = !slide_groups.empty() && slide_groups.size() == page_numbers.size();
  std::map<std::string, std::vector<std::string>> added_by_container;

  std::vector<std::string> added;
  for (size_t page_slot = 0; page_slot < page_numbers.size(); ++page_slot) {
    const int page_number = page_numbers[page_slot];
    const std::string parent = deck ? slide_groups[page_slot] : "#/body";
    const docv1::PageItem& page = document->pages().at(page_number);
    const cv::Mat& raster = renders[page_slot].raster;
    if (!renders[page_slot].unreadable.empty()) {
      // The page has a render and the engines never saw it: its figures,
      // their classes and their barcodes are missing, which is a loss the
      // caller has to be able to tell from a page that has none.
      ++report.pages_unreadable;
      report.warnings.push_back(
          Warning(docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE,
                  "office CV enrichment: the render of page " + std::to_string(page_number) +
                      " " + renders[page_slot].unreadable +
                      "; the page was not searched for figures")
              .on_page(page_number));
      continue;
    }
    if (raster.empty()) continue;
    // The page's coordinate space (twips for office documents) and the
    // render's pixel space share only their aspect ratio; every typed item's
    // provenance is in the former, so detected boxes convert on the way in.
    if (page.size().width() <= 0) {
      // The render is readable and still cannot be used: without the
      // page's size a box found on it converts to nothing. The same loss
      // as an unreadable render, told the same way.
      ++report.pages_unreadable;
      report.warnings.push_back(
          Warning(docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE,
                  "office CV enrichment: page " + std::to_string(page_number) +
                      " states no size, so nothing found on its render could be placed; "
                      "the page was not searched for figures")
              .on_page(page_number));
      continue;
    }
    const double scale = page.size().width() / static_cast<double>(raster.cols);

    std::vector<LayoutRegion> regions = enrichment.detector->detect_regions(raster);
    std::erase_if(regions, [](const LayoutRegion& region) { return region.label != "picture"; });
    std::ranges::stable_sort(regions, region_before);
    const std::string layout_model = enrichment.detector->model_name();
    std::vector<TopDownBox> taken = existing_picture_boxes(*document, page_number, page.size().height());
    const std::vector<TopDownBox> tables = existing_table_boxes(*document, page_number, page.size().height());
    for (auto& region : regions) {
      const TopDownBox box{region.left * scale, region.top * scale, region.right * scale,
                           region.bottom * scale};
      if (std::ranges::any_of(taken, [&box](const TopDownBox& have) { return same_place(have, box); }) ||
          std::ranges::any_of(tables, [&box](const TopDownBox& table) { return mostly_table(table, box); })) {
        ++report.pictures_deduplicated;
        continue;
      }
      taken.push_back(box);
      const cv::Mat crop = crop_region(raster, region);
      if (crop.empty()) continue;
      if (enrichment.classifier != nullptr) {
        region.figure_classes = enrichment.classifier->classify(crop);
      }
      const bool decode =
          enrichment.barcode_mode == PageScheduler::BarcodeMode::kAll ||
          (enrichment.barcode_mode == PageScheduler::BarcodeMode::kClassTriggered &&
           barcode_class(region));
      if (decode) region.barcodes = decode_barcodes(crop);
      added.push_back(append_figure(region, page_number, scale, layout_model, parent, document));
      added_by_container[parent].push_back(added.back());
    }
  }
  report.pictures_added = static_cast<int>(added.size());
  for (const auto& [container, refs] : added_by_container) {
    report.pictures_anchored += anchor_pictures_by_provenance(document, refs, container).anchored;
  }
  counters().pictures_added.fetch_add(static_cast<uint64_t>(report.pictures_added),
                                      std::memory_order_relaxed);
  counters().pictures_anchored.fetch_add(static_cast<uint64_t>(report.pictures_anchored),
                                         std::memory_order_relaxed);
  return report;
}

OfficeCvTotals office_cv_totals() {
  return OfficeCvTotals{
      .pictures_added = counters().pictures_added.load(std::memory_order_relaxed),
      .pictures_anchored = counters().pictures_anchored.load(std::memory_order_relaxed),
  };
}

}  // namespace grparse
