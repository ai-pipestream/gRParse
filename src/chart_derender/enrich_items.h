#pragma once

// How the enrich leg finds a document's items: the pictures a job sends
// (candidates.cpp), and the item an answer names (annotation_folds.cpp).

#include <string>
#include <vector>

#include "grparse/chart_derender.h"

namespace grparse::enrich {

namespace docv1 = ai::pipestream::document::v1;

bool has_tabular_chart(const docv1::PictureItem& picture);

std::vector<ChartCandidate> select_chart_candidates(const docv1::Document& document,
                                                    std::vector<std::string>* undecodable);

// Pictures that still need a description: inline pixels, no meta description,
// and matching the optional class allow/deny / min-confidence filters.
std::vector<ChartCandidate> picture_description_candidates(const docv1::Document& document,
                                                           const ChartDerenderOptions& options,
                                                           std::vector<std::string>* undecodable);

// The picture a wire self_ref names: the one that carries that self_ref, or,
// for a picture the arena never named (chart_derender_candidates sends those
// under "#/pictures/<index>"), the one at that index. Null when neither.
docv1::PictureItem* picture_for(const std::string& self_ref, docv1::Document* document);

docv1::BaseTextItem* text_item_for(const std::string& self_ref, docv1::Document* document);

}  // namespace grparse::enrich
