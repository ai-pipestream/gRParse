#include "grparse/office_cv_enrichment.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse/arena_ref.h"
#include "grparse/barcode_decoder.h"
#include "grparse/image_ref.h"
#include "grparse/document_geometry.h"
#include "grparse/document_reading_order.h"
#include "grparse/in_memory_document.h"
#include "grparse/region_geometry.h"
#include "office_known_pictures.h"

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

// The boxes of the formulas the document places on `page`.
std::vector<TopDownBox> existing_formula_boxes(const docv1::Document& document, int page,
                                               double page_height) {
  std::vector<TopDownBox> boxes;
  for (const auto& text : document.texts()) {
    if (!text.has_formula()) continue;
    for (const auto& entry : text.formula().base().prov()) {
      if (entry.page_no() != page || !entry.has_bbox()) continue;
      boxes.push_back(top_down_box(entry.bbox(), page_height));
    }
  }
  return boxes;
}

// How far, in gray levels, a pixel is from the paper to be ink. The render has
// no noise, and the pale fills of a diagram's boxes are 13 levels from white.
constexpr int kInkContrast = 8;

// The share of a detection's ink that formulas can leave uncovered: an
// equation's number, an edge the detector took in.
constexpr double kInkBesideFormulas = 0.2;

// The longest side of one connected stroke of that ink that is still a
// character, such as one of an equation's number: the height of the tallest
// formula, or fifteen points when that is less. A diagram's box or line is
// longer.
constexpr double kCharacterTwips = 300;

// How far out of a formula's box its glyphs reach at most. The arrow of a box
// beside a tall formula starts right behind it.
constexpr double kGlyphReachTwips = 80;

// How much of the paper beside a shaded paragraph a detection may take in: a
// strip as thin as this along one of its sides.
constexpr double kStripTwips = 25;

// How many pieces the bars in a stroke are, when every one goes from one of its
// ends to the other, give or take the slack.
std::optional<int> from_end_to_end(const cv::Mat& bars, cv::ConnectedComponentsTypes side, int length,
                                   int slack) {
  cv::Mat labels;
  cv::Mat pieces;
  cv::Mat centers;
  const int count = cv::connectedComponentsWithStats(bars, labels, pieces, centers);
  for (int i = 1; i < count; ++i) {
    if (pieces.at<int>(i, side) + slack <= length) return std::nullopt;
  }
  return count - 1;
}

// Whether a stroke is a rule, or some that meet, as around a table's cells or
// along a shaded paragraph: bars along the page's axes, each as long as the
// stroke is, that go on outside the detection. The lines of a diagram often
// leave the axes, an arrow has its head, and the bars of a step plot or a bent
// connector end where the line turns. Two bars each way close a box, and bars
// that meet are a drawing when one of them stops inside, at no other bar. A rule
// that goes on behind a formula does not stop: `seen` has it, where `beside`
// lacks what the formulas' boxes cover.
bool made_of_rules(const cv::Mat& stroke, int run, const cv::Rect& place, const cv::Mat& seen,
                   const cv::Mat& beside) {
  // Outside its image a stroke counts as going on, so a thin one would be a bar
  // both ways without the paper around it.
  cv::Mat framed;
  cv::copyMakeBorder(stroke, framed, run, run, run, run, cv::BORDER_CONSTANT, cv::Scalar::all(0));
  cv::Mat across;
  cv::Mat down;
  cv::morphologyEx(framed, across, cv::MORPH_OPEN, cv::Mat::ones(1, run, CV_8U));
  cv::morphologyEx(framed, down, cv::MORPH_OPEN, cv::Mat::ones(run, 1, CV_8U));
  if (cv::countNonZero(stroke) - cv::countNonZero(across | down) >= run) return false;
  const std::optional<int> rows = from_end_to_end(across, cv::CC_STAT_WIDTH, stroke.cols, run);
  const std::optional<int> columns = from_end_to_end(down, cv::CC_STAT_HEIGHT, stroke.rows, run);
  if (!rows || !columns || (*rows > 1 && *columns > 1)) return false;
  if (*rows > 0 && place.x > 0 && place.br().x < seen.cols) return false;
  if (*columns > 0 && place.y > 0 && place.br().y < seen.rows) return false;
  const auto drawn = [](const cv::Mat& part) { return cv::countNonZero(part) > 0; };
  if (*rows == 0 || *columns == 0) return true;
  // Whether the stroke leaves the detection at the side that starts at `from`,
  // or the ink in front of one of its pixels there comes out of the formula's
  // box or leaves the detection. The formula's own ink does neither.
  const cv::Rect inside({}, seen.size());
  const auto goes_on = [&](cv::Point from, const cv::Point& along, const cv::Point& out) {
    if (!inside.contains(from + out)) return true;
    for (; place.contains(from); from += along) {
      if (stroke.at<uint8_t>(from - place.tl()) == 0) continue;
      cv::Point next = from + out;
      while (inside.contains(next) && seen.at<uint8_t>(next) != 0 && beside.at<uint8_t>(next) == 0) next += out;
      if (!inside.contains(next) || seen.at<uint8_t>(next) != 0) return true;
    }
    return false;
  };
  const cv::Point last = place.br() - cv::Point(1, 1);
  const int near = 2 * run;
  return (goes_on(place.tl(), {1, 0}, {0, -1}) || drawn(across.rowRange(0, near)))
         && (goes_on({place.x, last.y}, {1, 0}, {0, 1})
             || drawn(across.rowRange(across.rows - near, across.rows)))
         && (goes_on(place.tl(), {0, 1}, {-1, 0}) || drawn(down.colRange(0, near)))
         && (goes_on({last.x, place.y}, {0, 1}, {1, 0}) || drawn(down.colRange(down.cols - near, down.cols)));
}

// Whether a detection is a formula, or a column of them, seen as a figure:
// next to nothing is drawn in it beside the formulas with their center in it.
// A diagram with formulas in its boxes has its lines and shapes beside them.
bool only_formulas(const std::vector<TopDownBox>& formulas, const TopDownBox& detected,
                   const cv::Mat& raster, const cv::Rect& region, double twips_per_pixel) {
  std::vector<cv::Rect> covered;
  double tallest = 0;
  for (const TopDownBox& formula : formulas) {
    const double x = (formula.left + formula.right) / 2;
    const double y = (formula.top + formula.bottom) / 2;
    if (x < detected.left || x > detected.right || y < detected.top || y > detected.bottom) continue;
    // A glyph can reach a little out of the formula's box.
    const double margin = std::min(0.1 * formula.height(), kGlyphReachTwips);
    const auto pixel = [twips_per_pixel](double value) {
      return static_cast<int>(std::lround(value / twips_per_pixel));
    };
    const cv::Point from(pixel(formula.left - margin), pixel(formula.top - margin));
    const cv::Point to(pixel(formula.right + margin), pixel(formula.bottom + margin));
    const cv::Rect inside = cv::Rect(from, to) & region;
    if (inside.empty()) continue;
    covered.push_back(inside - region.tl());
    tallest = std::max(tallest, formula.height() / twips_per_pixel);
  }
  if (covered.empty() || region.empty()) return false;
  cv::Mat gray;
  cv::cvtColor(raster(region), gray, cv::COLOR_BGR2GRAY);
  cv::Mat ink;
  cv::absdiff(gray, cv::Scalar(paper_shade(gray)), ink);
  ink = ink > kInkContrast;
  const int all = cv::countNonZero(ink);
  const cv::Mat seen = ink.clone();
  for (const cv::Rect& rect : covered) ink(rect).setTo(0);
  if (all == 0 || cv::countNonZero(ink) > kInkBesideFormulas * all) return false;
  // Little ink can still be a diagram, drawn in thin lines. A straight stroke
  // that reaches the detection's edge belongs to what is around it: a table's
  // rule, the edge of a shaded paragraph. One that reaches three of the edges
  // goes around the formulas: a diagram's frame.
  const double character = std::min(tallest, kCharacterTwips / twips_per_pixel);
  const int run = std::max(3, static_cast<int>(character / 2));
  cv::Mat labels;
  cv::Mat strokes;
  cv::Mat centers;
  const int count = cv::connectedComponentsWithStats(ink, labels, strokes, centers);
  for (int i = 1; i < count; ++i) {
    const cv::Rect stroke(strokes.at<int>(i, cv::CC_STAT_LEFT), strokes.at<int>(i, cv::CC_STAT_TOP),
                          strokes.at<int>(i, cv::CC_STAT_WIDTH), strokes.at<int>(i, cv::CC_STAT_HEIGHT));
    const int across = (stroke.x == 0) + (stroke.br().x == ink.cols);
    const int down = (stroke.y == 0) + (stroke.br().y == ink.rows);
    if (std::max(stroke.width, stroke.height) < character) continue;
    if (across + down == 3 && std::min(stroke.width, stroke.height) * twips_per_pixel <= kStripTwips) continue;
    if (across + down < 3 && made_of_rules(labels(stroke) == i, run, stroke, seen, ink)) continue;
    return false;
  }
  return true;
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
  if (const auto index = arena_index(parent, "#/groups/");
      index.has_value() && *index < document->groups_size()) {
    document->mutable_groups(*index)->add_children()->set_ref(ref);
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

// The pixels those renders decode to, as their headers state them.
uint64_t render_pixels(const docv1::Document& document, std::span<const int> page_numbers) {
  uint64_t pixels = 0;
  for (const int number : page_numbers) {
    const HeldImage held = held_image(document.pages().at(number).image());
    // One over the cap is never decoded.
    if (held.hold == ImageHold::kBytes && encoded_image_within_pixel_cap(held.bytes)) {
      pixels += encoded_image_pixels(held.bytes);
    }
  }
  return pixels;
}

// The renders of `page_numbers`, decoded side by side.
std::vector<PageRender> decode_page_images(const docv1::Document& document,
                                           std::span<const int> page_numbers) {
  std::vector<PageRender> renders(page_numbers.size());
  std::vector<std::exception_ptr> failures(page_numbers.size());
  std::atomic<size_t> next_slot{0};
  const auto decode_worker = [&] {
    for (;;) {
      const size_t slot = next_slot.fetch_add(1, std::memory_order_relaxed);
      if (slot >= page_numbers.size()) break;
      // Out of memory, say: an exception that left this thread would end
      // the process.
      try {
        renders[slot] = decode_page_image(document.pages().at(page_numbers[slot]));
      } catch (...) {
        failures[slot] = std::current_exception();
      }
    }
  };
  std::vector<std::jthread> workers;
  for (size_t w = 1; w < std::min(page_numbers.size(), kMaxDecodeWorkers); ++w) {
    workers.emplace_back(decode_worker);
  }
  decode_worker();
  workers.clear();
  for (const std::exception_ptr& failure : failures) {
    if (failure) std::rethrow_exception(failure);
  }
  return renders;
}

// Counts the page as one the engines never saw: its figures, their classes
// and their barcodes are missing, which is a loss the caller has to be able
// to tell from a page that has none.
void report_unreadable(int page_number, const std::string& why, OfficeCvReport* report) {
  ++report->pages_unreadable;
  report->warnings.push_back(
      Warning(docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE,
              "office CV enrichment: " + why + "; the page was not searched for figures")
          .on_page(page_number));
}

// Adds the figures of one page to the document under `parent` and returns
// their refs in (top, left) order.
std::vector<std::string> add_page_figures(const OfficeCvEnrichment& enrichment, int page_number,
                                          const PageRender& render, const std::string& parent,
                                          docv1::Document* document, OfficeCvReport* report) {
  std::vector<std::string> added;
  const docv1::PageItem& page = document->pages().at(page_number);
  const cv::Mat& raster = render.raster;
  if (!render.unreadable.empty()) {
    report_unreadable(page_number,
                      "the render of page " + std::to_string(page_number) + " " + render.unreadable,
                      report);
    return added;
  }
  if (raster.empty()) return added;
  // The page's coordinate space (twips for office documents) and the
  // render's pixel space share only their aspect ratio; every typed item's
  // provenance is in the former, so detected boxes convert on the way in.
  if (page.size().width() <= 0) {
    // The render is readable and still cannot be used: without the page's
    // size a box found on it converts to nothing. The same loss as an
    // unreadable render, told the same way.
    report_unreadable(page_number,
                      "page " + std::to_string(page_number) +
                          " states no size, so nothing found on its render could be placed",
                      report);
    return added;
  }
  const double scale = page.size().width() / static_cast<double>(raster.cols);

  std::vector<LayoutRegion> regions = enrichment.detector->detect_regions(raster);
  std::erase_if(regions, [](const LayoutRegion& region) { return region.label != "picture"; });
  std::ranges::stable_sort(regions, region_before);
  const std::string layout_model = enrichment.detector->model_name();
  const double page_height = page.size().height();
  OfficeKnownPictures known(*document, page_number, page_height);
  const std::vector<TopDownBox> formulas = existing_formula_boxes(*document, page_number, page_height);
  const std::vector<TopDownBox> tables = existing_table_boxes(*document, page_number, page_height);
  const auto page_box = [scale](const LayoutRegion& region) {
    return TopDownBox{region.left * scale, region.top * scale, region.right * scale,
                      region.bottom * scale};
  };
  // A slide has no anchors: its pictures are placed where they are drawn.
  const bool on_slide = parent != "#/body";
  // Everything that is at a place the document knows first, so that only what
  // is left over is looked for among the pictures drawn elsewhere.
  std::vector<LayoutRegion> elsewhere;
  std::vector<TopDownBox> taken;
  for (LayoutRegion& region : regions) {
    const TopDownBox box = page_box(region);
    if (known.at_place(box)) {
      ++report->pictures_deduplicated;
      continue;
    }
    if (std::ranges::any_of(taken, [&box](const TopDownBox& have) { return same_place(have, box); }) ||
        std::ranges::any_of(tables, [&box](const TopDownBox& table) { return mostly_table(table, box); }) ||
        only_formulas(formulas, box, raster, clip_region(region, raster.cols, raster.rows), scale)) {
      ++report->pictures_deduplicated;
      continue;
    }
    taken.push_back(box);
    elsewhere.push_back(std::move(region));
  }
  const std::vector<bool> drawn =
      on_slide ? std::vector<bool>(taken.size(), false) : known.drawn_at(taken, raster, scale);
  for (size_t i = 0; i < elsewhere.size(); ++i) {
    LayoutRegion& region = elsewhere[i];
    if (drawn[i]) {
      ++report->pictures_deduplicated;
      continue;
    }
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
  }
  return added;
}

// A deck's items sit in one group per slide, in slide order; a figure found
// on a slide belongs in that slide's group, read among its items, not after
// the whole slide in the body. Empty for a document that is not a deck.
std::vector<std::string> slide_group_refs(const docv1::Document& document) {
  std::vector<std::string> slide_groups;
  for (const auto& child : document.body().children()) {
    const auto index = arena_index(child.ref(), "#/groups/");
    if (index.has_value() && *index < document.groups_size() &&
        document.groups(*index).label() == docv1::GROUP_LABEL_SLIDE) {
      slide_groups.push_back(child.ref());
    }
  }
  if (slide_groups.size() != static_cast<size_t>(document.pages().size())) slide_groups.clear();
  return slide_groups;
}

}  // namespace

OfficeCvReport enrich_office_document(const OfficeCvEnrichment& enrichment,
                                      docv1::Document* document,
                                      const std::function<bool()>& cancelled) {
  OfficeCvReport report;
  if (enrichment.detector == nullptr || document == nullptr) return report;
  // The page map is a hash map; walking it directly numbers the pictures
  // arena in whatever order the map happens to hold, which differs run to
  // run. Page order is the only order a document has.
  std::vector<int> page_numbers;
  page_numbers.reserve(document->pages().size());
  for (const auto& [page_number, _] : document->pages()) page_numbers.push_back(page_number);
  std::ranges::sort(page_numbers);

  const std::vector<std::string> slide_groups = slide_group_refs(*document);
  std::map<std::string, std::vector<std::string>> added_by_container;
  const size_t window = std::max<size_t>(enrichment.page_window, 1);
  for (size_t first = 0; first < page_numbers.size(); first += window) {
    const auto pages = std::span<const int>(page_numbers).subspan(
        first, std::min(window, page_numbers.size() - first));
    // Held until these pages' rasters are gone; the next ones ask again.
    std::optional<HostMemoryGate::Hold> memory;
    if (enrichment.host_memory != nullptr) {
      memory = enrichment.host_memory->admit([&] { return cancelled && cancelled(); },
                                             render_pixels(*document, pages), RasterOrigin::kImage);
      if (!memory.has_value()) {
        report.stopped = true;
        return report;
      }
    }
    const std::vector<PageRender> renders = decode_page_images(*document, pages);
    for (size_t slot = 0; slot < pages.size(); ++slot) {
      const std::string parent = slide_groups.empty() ? "#/body" : slide_groups[first + slot];
      const std::vector<std::string> added =
          add_page_figures(enrichment, pages[slot], renders[slot], parent, document, &report);
      report.pictures_added += static_cast<int>(added.size());
      if (!added.empty()) std::ranges::copy(added, std::back_inserter(added_by_container[parent]));
    }
  }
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
