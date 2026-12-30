// The chunkers' options: what a request asks for and what it leaves unset.

#include "chunker.h"

#include <string>
#include <string_view>

#include "sentence_rules.h"

namespace grparse::chunking {

namespace parsev1 = ai::pipestream::parse::v1;

ChunkOptions chunk_options_from(const parsev1::HierarchicalChunkerOptions& options) {
  ChunkOptions out;
  out.use_markdown_tables = options.use_markdown_tables();
  out.include_raw_text = options.include_raw_text();
  if (options.has_use_markdown_images()) {
    out.use_markdown_images = options.use_markdown_images();
  }
  if (options.has_image_placeholder()) {
    out.image_placeholder = options.image_placeholder();
    out.image_placeholder_set = true;
  }
  return out;
}

ChunkOptions chunk_options_from(const parsev1::HybridChunkerOptions& options) {
  ChunkOptions out;
  out.use_markdown_tables = options.use_markdown_tables();
  out.include_raw_text = options.include_raw_text();
  if (options.has_use_markdown_images()) {
    out.use_markdown_images = options.use_markdown_images();
  }
  if (options.has_image_placeholder()) {
    out.image_placeholder = options.image_placeholder();
    out.image_placeholder_set = true;
  }
  return out;
}

void fill_chunker_settings(const parsev1::HierarchicalChunkerOptions& options,
                           parsev1::ChunkerSettings* out) {
  if (out == nullptr) return;
  parsev1::HierarchicalChunkerOptions* ran_with = out->mutable_hierarchical();
  *ran_with = options;
  // The jobkit model_dump defaults for what the request left unset.
  if (!ran_with->has_use_markdown_images()) ran_with->set_use_markdown_images(false);
  if (!ran_with->has_image_placeholder()) ran_with->set_image_placeholder("![IMAGE]");
}

void fill_chunker_settings(const parsev1::HybridChunkerOptions& options,
                           parsev1::ChunkerSettings* out) {
  if (out == nullptr) return;
  parsev1::HybridChunkerOptions* ran_with = out->mutable_hybrid();
  *ran_with = options;
  // Another engine reports the options it ran with itself (chunk_engine.h);
  // the defaults below are the built-in chunker's.
  if (ran_with->engine() == parsev1::CHUNK_ENGINE_TURBOEMBED) return;
  if (!ran_with->has_use_markdown_images()) ran_with->set_use_markdown_images(false);
  if (!ran_with->has_image_placeholder()) ran_with->set_image_placeholder("![IMAGE]");
  // jobkit's default tokenizer is a model name; gRParse counts with
  // wordish/1 unless told otherwise.
  if (!ran_with->has_tokenizer()) ran_with->set_tokenizer("wordish/1");
  if (!ran_with->has_merge_peers()) ran_with->set_merge_peers(true);
  ran_with->set_engine(parsev1::CHUNK_ENGINE_BUILTIN);
}

std::string hybrid_rules_digest(int max_tokens, bool merge_peers, std::string_view tokenizer) {
  return "grparse-hybrid/2;tok=" + std::string(tokenizer) +
         ";sent=" + std::string(kSentenceRules) +
         ";max_tokens=" + std::to_string(max_tokens) +
         ";merge_peers=" + (merge_peers ? "true" : "false");
}

}  // namespace grparse::chunking
