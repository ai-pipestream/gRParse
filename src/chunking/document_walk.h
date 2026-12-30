#pragma once

// The hierarchical walk (grparse-hier): the body tree in order, one chunk for
// each text, list, table and picture, under the headings in force there.

#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "../render/renderer_base.h"
#include "chunker.h"
#include "work_chunk.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

// Walks a document's body tree and gives one chunk per emitted unit. One walk
// for each object: run() hands its chunks out and keeps what it visited.
class Chunker {
 public:
  Chunker(const docv1::Document& document, const OffsetTable& offsets, const ChunkOptions& options);
  std::vector<WorkChunk> run();
  void report(parsev1::RenderOmissions* out) const;

 private:
  // Describes chunks another chunker cut, item by item, as this walk
  // describes its own (covered_items.h).
  friend class CoveredItems;

  // The item fields the chunkers fold regardless of which arena an item lives
  // in: where it came from on the page and which engine produced it.
  struct ItemView {
    const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov = nullptr;
    const google::protobuf::RepeatedPtrField<docv1::SourceType>* source = nullptr;
    // True for items in the texts arena, the only ones the offset table keys.
    bool is_text = false;
  };

  // A form's field region or one of its field items: containers that hold
  // no text of their own. A region's children are field items, and a field
  // item's children are the key and value text items (pdf_form_widgets.cpp,
  // the office form fold).
  struct FieldContainer {
    const google::protobuf::RepeatedPtrField<docv1::RefItem>* children;
    docv1::ContentLayer layer;
  };

  void leave_out(const std::string& ref);
  void note_not_serialized(const std::string& ref);
  void collect_caption_refs();
  const docv1::GroupItem* group_at(const std::string& ref) const;
  const docv1::BaseTextItem* text_at(const std::string& ref) const;
  const docv1::TableItem* table_at(const std::string& ref) const;
  const docv1::PictureItem* picture_at(const std::string& ref) const;
  const docv1::TrackItem* track_at(const std::string& ref) const;
  std::optional<FieldContainer> field_container_at(const std::string& ref) const;
  static bool excluded(docv1::ContentLayer layer);
  docv1::ContentLayer layer_of(const std::string& ref) const;
  std::optional<ItemView> view_of(const std::string& ref) const;
  std::string language_of(const docv1::BaseTextItem& item) const;
  static std::string text_of(const docv1::BaseTextItem& item);
  std::vector<std::string> trail_texts() const;
  void record_heading(int level, const std::string& text);
  static bool list_group(const docv1::GroupItem& group);
  void absorb(WorkChunk* chunk, const std::string& ref);
  std::vector<std::string> caption_texts(
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions, WorkChunk* chunk);
  void mark_exact(WorkChunk* chunk);
  void walk(const std::string& ref, int depth);
  void emit_inline_group(const std::string& ref, int depth);
  void emit_text(const std::string& ref, const docv1::BaseTextItem& item);
  void collect_list_entries(const std::string& group_ref, const docv1::GroupItem& group,
                            WorkChunk* chunk, std::vector<std::string>* lines,
                            std::vector<std::string>* floating, int depth);
  void collect_item_children(const std::string& item_ref, const docv1::BaseTextItem& item,
                             WorkChunk* chunk, std::vector<std::string>* lines,
                             std::vector<std::string>* floating, int depth);
  void emit_list(const std::string& ref, const docv1::GroupItem& group, int depth);
  void emit_table(const std::string& ref, const docv1::TableItem& table);
  void emit_picture(const std::string& ref, const docv1::PictureItem& picture);

  const docv1::Document& document_;
  const OffsetTable& offsets_;
  const ChunkOptions& options_;
  std::set<std::string> visited_;
  std::set<std::string> caption_refs_;
  // Every table this document's chunks serialize spends from it.
  render::GridBudget grid_budget_;
  // Caption references already taken by a floating item, so a reference two
  // of them name is serialized once.
  std::set<std::string> claimed_;
  // The heading trail in force, outermost first, each with the level that
  // recorded it.
  std::vector<std::pair<int, std::string>> trail_;
  std::vector<WorkChunk> chunks_;
  // Subtrees the walk left out for nesting past kMaximumNesting, and the
  // group or item each hangs from (the first kMaximumListedRefs).
  int too_deep_ = 0;
  std::vector<std::string> too_deep_refs_;
  // Key-value and form items the walk reached and could not serialize, and
  // their references (the first kMaximumListedRefs).
  int not_serialized_ = 0;
  std::vector<std::string> not_serialized_refs_;
};

}  // namespace grparse::chunking
