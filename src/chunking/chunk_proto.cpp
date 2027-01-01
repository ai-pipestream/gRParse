#include "chunk_proto.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../targets/sha256.h"
#include "chunker.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

// The one language every text item of the chunk is in, by what the
// document's fields record; absent when they disagree or any is unknown.
std::optional<std::string> chunk_language(const WorkChunk& work) {
  if (work.language_unknown || work.languages.size() != 1) return std::nullopt;
  return *work.languages.begin();
}

// Where the chunk's text came from, by its items' offset table sources.
parsev1::ChunkTextSource chunk_text_source(const WorkChunk& work) {
  if (work.saw_digital && work.saw_ocr) return parsev1::CHUNK_TEXT_SOURCE_MIXED;
  if (work.saw_digital) return parsev1::CHUNK_TEXT_SOURCE_DIGITAL;
  if (work.saw_ocr) return parsev1::CHUNK_TEXT_SOURCE_OCR;
  return parsev1::CHUNK_TEXT_SOURCE_UNSPECIFIED;
}

// The typed_metadata spelling of a text source; empty for UNSPECIFIED.
std::string_view text_source_name(parsev1::ChunkTextSource source) {
  switch (source) {
    case parsev1::CHUNK_TEXT_SOURCE_DIGITAL: return "digital";
    case parsev1::CHUNK_TEXT_SOURCE_OCR: return "ocr";
    case parsev1::CHUNK_TEXT_SOURCE_MIXED: return "mixed";
    default: return {};
  }
}

// The chunk's typed metadata, plus the source document's identity (origin hash and mimetype),
// which the reference chunker carries on every chunk's meta.
void stamp_typed_metadata(const WorkChunk& work, const docv1::DocumentOrigin& origin,
                          parsev1::Chunk* chunk) {
  auto& typed = *chunk->mutable_typed_metadata();
  if (work.min_confidence.has_value()) {
    typed["min_confidence"].set_double_value(*work.min_confidence);
  }
  if (const std::string_view source = text_source_name(chunk_text_source(work));
      !source.empty()) {
    typed["text_source"].set_string_value(std::string(source));
  }
  if (const auto language = chunk_language(work)) typed["language"].set_string_value(*language);
  if (origin.binary_hash() != 0) typed["binary_hash"].set_uint_value(origin.binary_hash());
  if (!origin.mimetype().empty()) typed["mimetype"].set_string_value(origin.mimetype());
}

// The chunk's storage key (Chunk.chunk_key): SHA-256 hex over the source
// bytes hash, every parse identity field, the chunk rules and the position,
// each length-prefixed so no two field lists spell the same bytes. Empty
// when the document cannot say which bytes or which parse it came from.
std::string chunk_key(const docv1::Document& document, const std::string& rules_digest,
                      int index) {
  if (document.origin().binary_hash() == 0 || !document.has_parse()) return {};
  const docv1::ParseIdentity& parse = document.parse();
  if (parse.producer().empty() || parse.options_digest().empty() ||
      parse.settings_digest().empty() || parse.build().empty()) {
    return {};
  }
  std::string material;
  for (const std::string& field :
       {std::format("{:016x}", document.origin().binary_hash()), parse.producer(),
        parse.build(), parse.settings_digest(), parse.options_digest(), rules_digest,
        std::to_string(index)}) {
    material += std::format("{}:{}", field.size(), field);
  }
  return targets::sha256_hex(material);
}

parsev1::Chunk to_proto(const WorkChunk& work, int index, std::string_view filename,
                        const ChunkOptions& options, const std::string& digest,
                        std::int32_t num_tokens, const docv1::Document& document) {
  const docv1::DocumentOrigin& origin = document.origin();
  parsev1::Chunk chunk;
  chunk.set_filename(std::string(filename));
  chunk.set_chunk_index(index);
  chunk.set_text(work.text);
  if (options.include_raw_text) chunk.set_raw_text(work.text);
  chunk.set_num_tokens(num_tokens);
  for (const auto& heading : work.headings) chunk.add_headings(heading);
  for (const auto& caption : work.captions) chunk.add_captions(caption);
  for (const auto& item : work.doc_items) chunk.add_doc_items(item);
  for (const int page : work.pages) chunk.add_page_numbers(page);
  chunk.set_text_source(chunk_text_source(work));
  if (work.offsets_known && work.offsets_complete) {
    chunk.set_start_offset(static_cast<std::int64_t>(work.start));
    chunk.set_end_offset(static_cast<std::int64_t>(work.end));
  }
  chunk.set_rules_digest(digest);
  if (document.has_parse()) chunk.set_producer(document.parse().producer());
  chunk.set_chunk_key(chunk_key(document, digest, index));
  stamp_typed_metadata(work, origin, &chunk);
  return chunk;
}

}  // namespace

std::vector<parsev1::Chunk> materialize(const std::vector<WorkChunk>& work,
                                        std::string_view filename,
                                        const ChunkOptions& options,
                                        const std::string& digest,
                                        const TokenCounter& counter,
                                        const docv1::Document& document) {
  std::vector<parsev1::Chunk> chunks;
  chunks.reserve(work.size());
  for (std::size_t index = 0; index < work.size(); ++index) {
    chunks.push_back(to_proto(work[index], static_cast<int>(index), filename, options, digest,
                              counter.count(contextualized(work[index])), document));
  }
  return chunks;
}

std::vector<parsev1::Chunk> materialize(const std::vector<WorkChunk>& work,
                                        const std::vector<CountedChunk>& counted,
                                        std::string_view filename, const ChunkOptions& options,
                                        const std::string& digest,
                                        const docv1::Document& document) {
  std::vector<parsev1::Chunk> chunks;
  chunks.reserve(work.size());
  for (std::size_t index = 0; index < work.size(); ++index) {
    chunks.push_back(to_proto(work[index], static_cast<int>(index), filename, options, digest,
                              counted[index].num_tokens, document));
    if (counted[index].over_budget) chunks.back().set_over_budget(true);
  }
  return chunks;
}

}  // namespace grparse::chunking
