#include "document_walk.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "../render/renderer_base.h"
#include "chunker.h"
#include "heading_content.h"
#include "table_text.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse::render::ArenaRef;
using grparse::render::parse_ref;
using grparse::render::text_base;
using grparse::render::trimmed;

namespace {

// A language tag in the canonical case RFC 5646 recommends: the primary
// subtag lower case, a four-letter script title case, a two-letter region
// upper case, everything else (and everything after a singleton) lower
// case; '_' is read as '-'. nullopt for a tag that is not shaped like one:
// an empty subtag, a character outside [A-Za-z0-9], a primary subtag that
// is not 2 to 8 letters, or any subtag longer than 8.
std::optional<std::string> canonical_language_tag(std::string_view raw) {
  if (raw.empty()) return std::nullopt;
  std::string out;
  out.reserve(raw.size());
  std::size_t position = 0;
  bool first = true;
  bool after_singleton = false;
  while (true) {
    const std::size_t end = raw.find_first_of("-_", position);
    const std::string_view subtag =
        raw.substr(position, end == std::string_view::npos ? std::string_view::npos
                                                           : end - position);
    if (subtag.empty() || subtag.size() > 8) return std::nullopt;
    bool letters = true;
    for (const unsigned char c : subtag) {
      if (!std::isalnum(c)) return std::nullopt;
      letters = letters && std::isalpha(c);
    }
    if (first && (!letters || subtag.size() < 2)) return std::nullopt;
    std::string part(subtag);
    std::ranges::transform(part, part.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!first && !after_singleton && letters) {
      if (part.size() == 2) {
        std::ranges::transform(part, part.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
      } else if (part.size() == 4) {
        part[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(part[0])));
      }
    }
    if (!first && subtag.size() == 1) after_singleton = true;
    if (!first) out.push_back('-');
    out += part;
    first = false;
    if (end == std::string_view::npos) break;
    position = end + 1;
  }
  return out;
}

// How deep the walk follows nested groups and items. The recursion is one
// frame per level, so a markup source nested tens of thousands deep would
// otherwise overflow a worker's stack; a subtree past this depth is left
// out with one log line per document, and counted for the caller.
constexpr int kMaximumNesting = 256;

// The references the omission report names per kind, the bound the grid
// budget lists its tables under: the counts cover everything, the lists
// stay small on a document built to overflow them.
constexpr std::size_t kMaximumListedRefs = render::GridBudget::kMaximumListedTables;

}  // namespace

Chunker::Chunker(const docv1::Document& document, const OffsetTable& offsets,
                 const ChunkOptions& options)
    : document_(document), offsets_(offsets), options_(options) {
  collect_caption_refs();
}

std::vector<WorkChunk> Chunker::run() {
  walk("#/body", 0);
  // A chunk with no text item (a lone table or picture) is in the
  // document's language, when the document records one.
  const std::string declared =
      canonical_language_tag(document_.source_meta().language()).value_or(std::string());
  for (auto& chunk : chunks_) {
    if (chunk.languages.empty() && !chunk.language_unknown && !declared.empty()) {
      chunk.languages.insert(declared);
    }
  }
  if (too_deep_ > 0) {
    std::println(stderr,
                 "gRParse chunker: {} subtree(s) nested deeper than {} levels left out",
                 too_deep_, kMaximumNesting);
  }
  return std::move(chunks_);
}

// What the walk left out of the chunks, for the caller (chunker.h): the
// tables its grid budget cut, the subtrees past kMaximumNesting, and the
// items text/1 has no form for. Leaves `out` untouched when run() chunked
// everything it serializes.
void Chunker::report(parsev1::RenderOmissions* out) const {
  if (out == nullptr) return;
  render::report_omissions(grid_budget_, document_, out);
  if (too_deep_ > 0) {
    out->set_subtrees_too_deep(too_deep_);
    for (const auto& ref : too_deep_refs_) out->add_too_deep_refs(ref);
  }
  if (not_serialized_ > 0) {
    out->set_items_not_serialized(not_serialized_);
    for (const auto& ref : not_serialized_refs_) out->add_not_serialized_refs(ref);
  }
}

// Records that nothing below `ref` chunks: it sits past kMaximumNesting.
void Chunker::leave_out(const std::string& ref) {
  ++too_deep_;
  if (too_deep_refs_.size() < kMaximumListedRefs) too_deep_refs_.push_back(ref);
}

// Counts `ref` when it names a key-value or form item of a layer that
// chunks. Anything else that reaches the end of the walk is a reference
// to no item, which is not content the chunks are missing.
void Chunker::note_not_serialized(const std::string& ref) {
  const ArenaRef parsed = parse_ref(ref);
  docv1::ContentLayer layer = docv1::CONTENT_LAYER_UNSPECIFIED;
  if (parsed.kind == ArenaRef::kKeyValue &&
      parsed.index < document_.key_value_items_size()) {
    layer = document_.key_value_items(parsed.index).content_layer();
  } else if (parsed.kind == ArenaRef::kForm && parsed.index < document_.form_items_size()) {
    layer = document_.form_items(parsed.index).content_layer();
  } else {
    return;
  }
  if (excluded(layer)) return;
  ++not_serialized_;
  if (not_serialized_refs_.size() < kMaximumListedRefs) not_serialized_refs_.push_back(ref);
}

// Captions and footnotes both chunk through the floating item that names
// them, never on their own.
void Chunker::collect_caption_refs() {
  const auto claim = [this](const auto& item) {
    for (const auto& ref : item.captions()) caption_refs_.insert(ref.ref());
    for (const auto& ref : item.footnotes()) caption_refs_.insert(ref.ref());
  };
  for (const auto& item : document_.tables()) claim(item);
  for (const auto& item : document_.pictures()) claim(item);
  for (const auto& item : document_.tracks()) claim(item);
  for (const auto& item : document_.texts()) {
    if (item.item_case() == docv1::BaseTextItem::kCode) claim(item.code());
  }
}

const docv1::GroupItem* Chunker::group_at(const std::string& ref) const {
  if (ref == "#/body") return &document_.body();
  if (ref == "#/furniture") return &document_.furniture();
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kGroup && parsed.index < document_.groups_size()) {
    return &document_.groups(parsed.index);
  }
  return nullptr;
}

const docv1::BaseTextItem* Chunker::text_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kText && parsed.index < document_.texts_size()) {
    return &document_.texts(parsed.index);
  }
  return nullptr;
}

const docv1::TableItem* Chunker::table_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kTable && parsed.index < document_.tables_size()) {
    return &document_.tables(parsed.index);
  }
  return nullptr;
}

const docv1::PictureItem* Chunker::picture_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kPicture && parsed.index < document_.pictures_size()) {
    return &document_.pictures(parsed.index);
  }
  return nullptr;
}

const docv1::TrackItem* Chunker::track_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kTrack && parsed.index < document_.tracks_size()) {
    return &document_.tracks(parsed.index);
  }
  return nullptr;
}

std::optional<Chunker::FieldContainer> Chunker::field_container_at(const std::string& ref) const {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kFieldRegion && parsed.index < document_.field_regions_size()) {
    const auto& region = document_.field_regions(parsed.index);
    return FieldContainer{&region.children(), region.content_layer()};
  }
  if (parsed.kind == ArenaRef::kFieldItem && parsed.index < document_.field_items_size()) {
    const auto& item = document_.field_items(parsed.index);
    return FieldContainer{&item.children(), item.content_layer()};
  }
  return std::nullopt;
}

// Only the body layer chunks. An unspecified layer is the producer default
// and counts as body; every other layer is one the producer chose
// deliberately, so its subtree is left out entirely.
bool Chunker::excluded(docv1::ContentLayer layer) {
  return layer != docv1::CONTENT_LAYER_BODY &&
         layer != docv1::CONTENT_LAYER_UNSPECIFIED;
}

docv1::ContentLayer Chunker::layer_of(const std::string& ref) const {
  if (const auto* group = group_at(ref)) return group->content_layer();
  if (const auto* text = text_at(ref)) {
    if (text->item_case() == docv1::BaseTextItem::kCode) {
      return text->code().content_layer();
    }
    const auto* base = text_base(*text);
    return base == nullptr ? docv1::CONTENT_LAYER_UNSPECIFIED : base->content_layer();
  }
  if (const auto* table = table_at(ref)) return table->content_layer();
  if (const auto* picture = picture_at(ref)) return picture->content_layer();
  if (const auto* track = track_at(ref)) return track->content_layer();
  if (const auto field = field_container_at(ref)) return field->layer;
  return docv1::CONTENT_LAYER_UNSPECIFIED;
}

std::optional<Chunker::ItemView> Chunker::view_of(const std::string& ref) const {
  if (const auto* text = text_at(ref)) {
    if (text->item_case() == docv1::BaseTextItem::kCode) {
      return ItemView{&text->code().prov(), &text->code().source(), true};
    }
    const auto* base = text_base(*text);
    if (base == nullptr) return std::nullopt;
    return ItemView{&base->prov(), &base->source(), true};
  }
  if (const auto* table = table_at(ref)) {
    return ItemView{&table->prov(), &table->source(), false};
  }
  if (const auto* picture = picture_at(ref)) {
    return ItemView{&picture->prov(), &picture->source(), false};
  }
  if (const auto* track = track_at(ref)) {
    return ItemView{&track->prov(), &track->source(), false};
  }
  return std::nullopt;
}

// The language a text item is in, as the document's fields record it: the
// item's own tag (the raw tag when it is well formed, else the enum's
// subtag), falling back to the document-level language. Always in
// canonical case; empty when nothing usable is recorded.
std::string Chunker::language_of(const docv1::BaseTextItem& item) const {
  const docv1::LanguageMetaField* field = nullptr;
  if (item.item_case() == docv1::BaseTextItem::kCode) {
    if (item.code().has_meta() && item.code().meta().has_language()) {
      field = &item.code().meta().language();
    }
  } else if (const auto* base = text_base(item);
             base != nullptr && base->has_meta() && base->meta().has_language()) {
    field = &base->meta().language();
  }
  if (field != nullptr) {
    if (auto tag = canonical_language_tag(field->code_raw())) return *std::move(tag);
    if (field->code() != docv1::HUMAN_LANGUAGE_LABEL_UNSPECIFIED) {
      const std::string name = docv1::HumanLanguageLabel_Name(field->code());
      if (auto tag = canonical_language_tag(
              std::string_view(name).substr(std::string_view("HUMAN_LANGUAGE_LABEL_").size()))) {
        return *std::move(tag);
      }
    }
  }
  return canonical_language_tag(document_.source_meta().language()).value_or(std::string());
}

std::string Chunker::text_of(const docv1::BaseTextItem& item) {
  if (item.item_case() == docv1::BaseTextItem::kCode) return item.code().text();
  const auto* base = text_base(item);
  return base == nullptr ? std::string() : base->text();
}

std::vector<std::string> Chunker::trail_texts() const {
  std::vector<std::string> headings;
  headings.reserve(trail_.size());
  for (const auto& [level, text] : trail_) headings.push_back(text);
  return headings;
}

void Chunker::record_heading(int level, const std::string& text) {
  while (!trail_.empty() && trail_.back().first >= level) trail_.pop_back();
  if (!trimmed(text).empty()) trail_.emplace_back(level, text);
}

bool Chunker::list_group(const docv1::GroupItem& group) {
  return group.label() == docv1::GROUP_LABEL_LIST ||
         group.label() == docv1::GROUP_LABEL_ORDERED_LIST;
}

// Records one consumed item on the chunk: its reference, the pages it
// proves, the confidence its producer reported, and its offset entry.
void Chunker::absorb(WorkChunk* chunk, const std::string& ref) {
  visited_.insert(ref);
  chunk->doc_items.push_back(ref);
  const auto view = view_of(ref);
  if (!view.has_value()) return;
  for (const auto& provenance : *view->prov) {
    if (provenance.page_no() > 0) chunk->pages.insert(provenance.page_no());
  }
  for (const auto& source : *view->source) {
    if (!source.has_collector() || !source.collector().has_confidence()) continue;
    const double confidence = source.collector().confidence();
    if (!chunk->min_confidence.has_value() || confidence < *chunk->min_confidence) {
      chunk->min_confidence = confidence;
    }
  }
  if (!view->is_text) return;
  if (const auto* text = text_at(ref)) {
    std::string language = language_of(*text);
    if (language.empty()) {
      chunk->language_unknown = true;
    } else {
      chunk->languages.insert(std::move(language));
    }
  }
  const auto entry = offsets_.find(ref);
  if (entry == offsets_.end()) {
    chunk->offsets_complete = false;
    return;
  }
  if (!chunk->offsets_known) {
    chunk->start = entry->second.start;
    chunk->end = entry->second.end;
    chunk->offsets_known = true;
  } else {
    chunk->start = std::min(chunk->start, entry->second.start);
    chunk->end = std::max(chunk->end, entry->second.end);
  }
  if (entry->second.source == parsev1::TEXT_SOURCE_DIGITAL_PDF) chunk->saw_digital = true;
  if (entry->second.source == parsev1::TEXT_SOURCE_OCR) chunk->saw_ocr = true;
}

// The caption texts a table or picture claims, in reference order. Each is
// absorbed so the walk never emits it a second time.
std::vector<std::string> Chunker::caption_texts(
    const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions, WorkChunk* chunk) {
  std::vector<std::string> texts;
  for (const auto& ref : captions) {
    const auto* text = text_at(ref.ref());
    if (text == nullptr) continue;
    // One caption, one chunk: a reference two floating items both name is
    // claimed by the first of them, the way the export renderers render it
    // once. Absorbing it twice would repeat the text, repeat the reference,
    // and widen both chunks' spans into an overlap.
    if (!claimed_.insert(ref.ref()).second) continue;
    absorb(chunk, ref.ref());
    const std::string body = text_of(*text);
    if (!trimmed(body).empty()) texts.push_back(body);
  }
  return texts;
}

void Chunker::mark_exact(WorkChunk* chunk) {
  chunk->offsets_exact =
      chunk->offsets_known && chunk->offsets_complete &&
      chunk->doc_items.size() == 1 &&
      chunk->end >= chunk->start &&
      chunk->end - chunk->start == codepoint_length(chunk->text);
}

void Chunker::walk(const std::string& ref, int depth) {
  if (depth > kMaximumNesting) {
    leave_out(ref);
    return;
  }
  if (!visited_.insert(ref).second) return;
  if (excluded(layer_of(ref))) return;
  if (const auto* group = group_at(ref)) {
    if (list_group(*group)) {
      emit_list(ref, *group, depth);
      return;
    }
    if (group->label() == docv1::GROUP_LABEL_INLINE) {
      emit_inline_group(ref, depth);
      return;
    }
    // Every other group is structure, not content: it emits nothing of its
    // own and its children chunk in place.
    for (const auto& child : group->children()) walk(child.ref(), depth + 1);
    return;
  }
  if (const auto* text = text_at(ref)) {
    emit_text(ref, *text);
    const auto* base = text->item_case() == docv1::BaseTextItem::kCode
                           ? nullptr
                           : text_base(*text);
    if (base != nullptr) {
      for (const auto& child : base->children()) walk(child.ref(), depth + 1);
    }
    return;
  }
  if (const auto* table = table_at(ref)) {
    emit_table(ref, *table);
    return;
  }
  if (const auto* picture = picture_at(ref)) {
    emit_picture(ref, *picture);
    return;
  }
  if (const auto* track = track_at(ref)) {
    for (const auto& child : track->children()) walk(child.ref(), depth + 1);
    return;
  }
  if (const auto field = field_container_at(ref)) {
    // A field region and its field items are structure, like a group: the
    // form's content is the key and value text items under them, and each
    // of those chunks as the text item it is. Stopping here left every
    // field name and value of a filled-in form out of the chunks.
    for (const auto& child : *field->children) walk(child.ref(), depth + 1);
    return;
  }
  // Key-value and form areas hold graph cells, not text items, and have no
  // text/1 serialization; they contribute no chunk rather than a guessed
  // one.
  // They are counted, so that no chunk is not read as no content.
  note_not_serialized(ref);
}

void Chunker::emit_inline_group(const std::string& ref, int depth) {
  std::vector<std::string> item_refs;
  std::vector<std::string> overflow_refs;
  collect_inline_group_runs(document_, ref, caption_refs_, &visited_, &item_refs, &overflow_refs);
  WorkChunk chunk;
  chunk.headings = trail_texts();
  for (const auto& item_ref : item_refs) {
    const auto* text = text_at(item_ref);
    if (text == nullptr) continue;
    absorb(&chunk, item_ref);
    chunk.text.append(inline_run_text(*text));
  }
  if (!trimmed(chunk.text).empty()) {
    mark_exact(&chunk);
    chunks_.push_back(std::move(chunk));
  }
  for (const auto& other_ref : overflow_refs) walk(other_ref, depth + 1);
}

void Chunker::emit_text(const std::string& ref, const docv1::BaseTextItem& item) {
  // A caption or footnote chunks through the item that claims it.
  if (caption_refs_.contains(ref)) return;
  if (item.item_case() == docv1::BaseTextItem::kTitle) {
    record_heading(0, resolve_rich_heading_text(document_, item.title().base(), &visited_));
    return;
  }
  if (item.item_case() == docv1::BaseTextItem::kSectionHeader) {
    const auto& header = item.section_header();
    record_heading(header.level(),
                   resolve_rich_heading_text(document_, header.base(), &visited_));
    return;
  }
  WorkChunk chunk;
  chunk.headings = trail_texts();
  absorb(&chunk, ref);
  chunk.text = text_of(item);
  if (item.item_case() == docv1::BaseTextItem::kCode) {
    // A code block's footnotes follow it in its chunk (docling-core #675).
    std::vector<std::string> lines{chunk.text};
    for (std::string& footnote : caption_texts(item.code().footnotes(), &chunk)) {
      lines.push_back(std::move(footnote));
    }
    chunk.text = join(lines, "\n");
  }
  if (trimmed(chunk.text).empty()) return;
  mark_exact(&chunk);
  chunks_.push_back(std::move(chunk));
}

// A list's entries, depth first: each item's line, then whatever the item
// holds. Tables and pictures inside the list go to `floating` and chunk on
// their own once the list has. `group_ref` is the group's own reference.
void Chunker::collect_list_entries(const std::string& group_ref, const docv1::GroupItem& group,
                                   WorkChunk* chunk, std::vector<std::string>* lines,
                                   std::vector<std::string>* floating, int depth) {
  if (depth > kMaximumNesting) {
    leave_out(group_ref);
    return;
  }
  const bool ordered = group.label() == docv1::GROUP_LABEL_ORDERED_LIST;
  int position = 0;
  for (const auto& child : group.children()) {
    const std::string& ref = child.ref();
    if (visited_.contains(ref) || excluded(layer_of(ref))) continue;
    if (const auto* nested = group_at(ref)) {
      visited_.insert(ref);
      chunk->doc_items.push_back(ref);
      // A nested list flattens into the same chunk; its own numbering
      // restarts, matching how it reads on the page.
      collect_list_entries(ref, *nested, chunk, lines, floating, depth + 1);
      continue;
    }
    const auto* text = text_at(ref);
    if (text == nullptr) {
      floating->push_back(ref);
      continue;
    }
    absorb(chunk, ref);
    const std::string body = text_of(*text);
    if (!trimmed(body).empty()) {
      ++position;
      lines->push_back((ordered ? std::to_string(position) + ". " : std::string("- ")) +
                       body);
    }
    collect_item_children(ref, *text, chunk, lines, floating, depth + 1);
  }
}

// What a list item holds rides inside its list, the way docling-core
// nests a sub-list under its ListItem: a nested group flattens in place
// and any other text item takes a line of its own. `item_ref` is the
// item's own reference.
void Chunker::collect_item_children(const std::string& item_ref, const docv1::BaseTextItem& item,
                                    WorkChunk* chunk, std::vector<std::string>* lines,
                                    std::vector<std::string>* floating, int depth) {
  if (depth > kMaximumNesting) {
    leave_out(item_ref);
    return;
  }
  const auto* base =
      item.item_case() == docv1::BaseTextItem::kCode ? nullptr : text_base(item);
  if (base == nullptr) return;
  for (const auto& child : base->children()) {
    const std::string& ref = child.ref();
    if (visited_.contains(ref) || excluded(layer_of(ref))) continue;
    if (const auto* nested = group_at(ref)) {
      visited_.insert(ref);
      chunk->doc_items.push_back(ref);
      collect_list_entries(ref, *nested, chunk, lines, floating, depth + 1);
      continue;
    }
    const auto* text = text_at(ref);
    if (text == nullptr) {
      floating->push_back(ref);
      continue;
    }
    absorb(chunk, ref);
    const std::string body = text_of(*text);
    if (!trimmed(body).empty()) lines->push_back(body);
    collect_item_children(ref, *text, chunk, lines, floating, depth + 1);
  }
}

void Chunker::emit_list(const std::string& ref, const docv1::GroupItem& group, int depth) {
  WorkChunk chunk;
  chunk.headings = trail_texts();
  chunk.doc_items.push_back(ref);
  std::vector<std::string> lines;
  std::vector<std::string> floating;
  collect_list_entries(ref, group, &chunk, &lines, &floating, depth + 1);
  chunk.text = join(lines, "\n");
  if (!trimmed(chunk.text).empty()) chunks_.push_back(std::move(chunk));
  for (const auto& item : floating) walk(item, depth + 1);
}

void Chunker::emit_table(const std::string& ref, const docv1::TableItem& table) {
  WorkChunk chunk;
  chunk.headings = trail_texts();
  absorb(&chunk, ref);
  chunk.captions = caption_texts(table.captions(), &chunk);
  std::vector<std::string> lines = chunk.captions;
  const std::string body = options_.use_markdown_tables
                               ? serialize_table_markdown(table.data(), grid_budget_)
                               : serialize_table_triplets(table.data(), grid_budget_);
  if (!body.empty()) lines.push_back(body);
  // The table's footnotes follow its body (docling-core #675); they are
  // absorbed like the captions but are not captions.
  for (std::string& footnote : caption_texts(table.footnotes(), &chunk)) {
    lines.push_back(std::move(footnote));
  }
  chunk.text = join(lines, "\n");
  if (trimmed(chunk.text).empty()) return;
  chunks_.push_back(std::move(chunk));
}

void Chunker::emit_picture(const std::string& ref, const docv1::PictureItem& picture) {
  WorkChunk chunk;
  chunk.headings = trail_texts();
  absorb(&chunk, ref);
  chunk.captions = caption_texts(picture.captions(), &chunk);
  std::vector<std::string> lines;
  if (options_.use_markdown_images) {
    // Jobkit default when the field is unset; an explicit empty wire value
    // stays empty so callers can suppress the placeholder while still
    // opting into image-aware serialization.
    const std::string placeholder =
        options_.image_placeholder_set ? options_.image_placeholder : "![IMAGE]";
    if (!placeholder.empty()) lines.push_back(placeholder);
  }
  // Footnotes sit between the image and the captions, the order the
  // Markdown export gives a picture (docling-core #675).
  for (std::string& footnote : caption_texts(picture.footnotes(), &chunk)) {
    lines.push_back(std::move(footnote));
  }
  lines.insert(lines.end(), chunk.captions.begin(), chunk.captions.end());
  chunk.text = join(lines, "\n");
  if (trimmed(chunk.text).empty()) return;
  chunks_.push_back(std::move(chunk));
}

}  // namespace grparse::chunking
