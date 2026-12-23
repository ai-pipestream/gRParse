// Which items an enrich job sends: the pictures whose pixels decode and whose
// class the options allow, and the code and formula items.

#include "grparse/chart_derender.h"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/image_ref.h"
#include "enrich_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace enrich;

namespace {

// The classes the enrich service itself treats as charts (its ItemSelector
// matches the top prediction exactly, lowercased), so a picture sent here
// is one it will select rather than skip.
bool chart_class(std::string_view name) {
  return name == "bar_chart" || name == "line_chart" || name == "pie_chart";
}

// The classifier's top verdict: the wire annotation first (the CV path
// writes both), the meta prediction list otherwise.
std::string top_class(const docv1::PictureItem& picture) {
  for (const docv1::PictureAnnotation& annotation : picture.annotations()) {
    if (annotation.has_classification() &&
        annotation.classification().predicted_classes_size() > 0) {
      return annotation.classification().predicted_classes(0).class_name();
    }
  }
  if (picture.has_meta() && picture.meta().has_classification() &&
      picture.meta().classification().predictions_size() > 0) {
    return picture.meta().classification().predictions(0).class_name();
  }
  return std::string();
}

double top_confidence(const docv1::PictureItem& picture) {
  for (const docv1::PictureAnnotation& annotation : picture.annotations()) {
    if (annotation.has_classification() &&
        annotation.classification().predicted_classes_size() > 0) {
      return annotation.classification().predicted_classes(0).confidence();
    }
  }
  if (picture.has_meta() && picture.meta().has_classification() &&
      picture.meta().classification().predictions_size() > 0) {
    return picture.meta().classification().predictions(0).confidence();
  }
  return 0.0;
}

bool class_allowed(const std::string& name, const ChartDerenderOptions& options) {
  if (name.empty()) {
    // No classifier verdict: allow lists require a named class; with only a
    // deny list or no filters, keep the picture.
    return options.picture_description_allow.empty();
  }
  if (!options.picture_description_allow.empty()) {
    if (std::ranges::find(options.picture_description_allow, name) ==
        options.picture_description_allow.end()) {
      return false;
    }
  }
  if (std::ranges::find(options.picture_description_deny, name) !=
      options.picture_description_deny.end()) {
    return false;
  }
  return true;
}

}  // namespace

bool enrich::has_tabular_chart(const docv1::PictureItem& picture) {
  return std::ranges::any_of(picture.annotations(), [](const docv1::PictureAnnotation& one) {
    return one.has_tabular_chart();
  });
}

namespace {

// What a picture's image reference held when its pixels were asked for.
enum class InlinePixels {
  // Decoded: the bytes and their mimetype are filled in.
  kDecoded,
  // Not a data: URI (an external reference, or no URI): not pixels this
  // side holds, so the picture is not one this leg can send.
  kNone,
  // A data: URI whose payload is not base64 or is empty: pixels the
  // document claims to hold inline and that cannot be read.
  kUndecodable,
};

// The picture's own pixels: ImageRef.data, or a data: URI from a producer
// that still spells them that way. The media type is the one the document
// declares for them.
InlinePixels held_pixels(const docv1::ImageRef& image, std::string* mimetype,
                         std::string* bytes) {
  HeldImage held = held_image(image);
  switch (held.hold) {
    case ImageHold::kNothing:
    case ImageHold::kReference:
      return InlinePixels::kNone;
    case ImageHold::kUndecodable:
      return InlinePixels::kUndecodable;
    case ImageHold::kBytes:
      break;
  }
  *mimetype = std::move(held.mimetype);
  *bytes = std::move(held.bytes);
  return InlinePixels::kDecoded;
}

// The candidate for the picture at `index`, when its pixels decode. A
// picture whose inline pixels do not decode is skipped, and named in
// `undecodable` (when given) so the leg can say it was never sent.
bool decoded_candidate(const docv1::PictureItem& picture, int index, ChartCandidate* candidate,
                       std::vector<std::string>* undecodable) {
  candidate->self_ref = picture.self_ref().empty() ? "#/pictures/" + std::to_string(index)
                                                   : picture.self_ref();
  const InlinePixels pixels = held_pixels(picture.image(), &candidate->mimetype, &candidate->bytes);
  if (pixels == InlinePixels::kUndecodable && undecodable != nullptr) {
    undecodable->push_back(candidate->self_ref);
  }
  if (pixels != InlinePixels::kDecoded) return false;
  candidate->picture_index = index;
  return true;
}

}  // namespace

std::vector<ChartCandidate> enrich::select_chart_candidates(const docv1::Document& document,
                                                            std::vector<std::string>* undecodable) {
  std::vector<ChartCandidate> candidates;
  for (int index = 0; index < document.pictures_size(); index++) {
    const docv1::PictureItem& picture = document.pictures(index);
    const bool verdict = chart_class(top_class(picture)) ||
                         picture.label() == docv1::DOC_ITEM_LABEL_CHART;
    if (!verdict || has_tabular_chart(picture) || !picture.has_image()) continue;
    ChartCandidate candidate;
    if (!decoded_candidate(picture, index, &candidate, undecodable)) continue;
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

std::vector<ChartCandidate> chart_derender_candidates(const docv1::Document& document) {
  return select_chart_candidates(document, nullptr);
}

std::vector<ChartCandidate> enrich::picture_description_candidates(
    const docv1::Document& document, const ChartDerenderOptions& options,
    std::vector<std::string>* undecodable) {
  std::vector<ChartCandidate> candidates;
  for (int index = 0; index < document.pictures_size(); index++) {
    const docv1::PictureItem& picture = document.pictures(index);
    if (!picture.has_image()) continue;
    if (picture.has_meta() && picture.meta().has_description() &&
        !picture.meta().description().text().empty()) {
      continue;
    }
    if (!class_allowed(top_class(picture), options)) continue;
    if (options.picture_description_min_confidence > 0.0 &&
        top_confidence(picture) < options.picture_description_min_confidence) {
      continue;
    }
    ChartCandidate candidate;
    if (!decoded_candidate(picture, index, &candidate, undecodable)) continue;
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

std::map<std::string, int> enrichable_items(const docv1::Document& document,
                                            const ChartDerenderOptions& options) {
  std::map<std::string, int> items;
  std::vector<std::string> undecodable;
  if (options.do_chart_extraction) {
    int outputs = 1;
    if (options.chart_extraction.has_value()) {
      outputs = static_cast<int>(options.chart_extraction->chart2csv) +
                static_cast<int>(options.chart_extraction->chart2summary) +
                static_cast<int>(options.chart_extraction->chart2code);
    }
    for (const ChartCandidate& chart : select_chart_candidates(document, &undecodable)) {
      items[chart.self_ref] += outputs;
    }
  }
  if (options.do_picture_description) {
    for (const ChartCandidate& picture :
         picture_description_candidates(document, options, &undecodable)) {
      ++items[picture.self_ref];
    }
  }
  for (int index = 0; index < document.texts_size(); index++) {
    const docv1::BaseTextItem& item = document.texts(index);
    const bool code = options.do_code_enrichment && item.has_code();
    const bool formula = options.do_formula_enrichment && item.has_formula();
    if (!code && !formula) continue;
    const std::string& self_ref =
        code ? item.code().self_ref() : item.formula().base().self_ref();
    ++items[self_ref.empty() ? "#/texts/" + std::to_string(index) : self_ref];
  }
  return items;
}

}  // namespace grparse
