#pragma once

// How a table reads inside a chunk: as value triplets, or as a Markdown table.

#include <string>

#include "../render/renderer_base.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;

std::string serialize_table_triplets(const docv1::TableData& data, render::GridBudget& budget);

std::string serialize_table_markdown(const docv1::TableData& data, render::GridBudget& budget);

}  // namespace grparse::chunking
