// The hierarchical walk: headings, lists, layers, offsets, and what it leaves out.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include "../../src/chunking/chunker.h"
#include "../../src/chunking/token_counter.h"
#include "support/check.h"

namespace chunking_test {

namespace {

std::string add_empty_section_with_text_child(docv1::Document* document,
                                              const std::string& child_text, int level) {
  const std::string header_ref = next_text_ref(*document);
  auto* header = document->add_texts()->mutable_section_header();
  header->set_level(level);
  fill_base(header->mutable_base(), header_ref, "", 0);
  document->mutable_body()->add_children()->set_ref(header_ref);
  const std::string child_ref = next_text_ref(*document);
  fill_base(document->add_texts()->mutable_text()->mutable_base(), child_ref, child_text, 0);
  header->mutable_base()->add_children()->set_ref(child_ref);
  // The child is owned by the heading, not the body: #924 folds it into the
  // heading context and the hierarchical walk must not emit it twice.
  return header_ref;
}

// Deterministic protobuf bytes: the metadata map has no intrinsic field
// order, so byte comparisons must ask for the canonical one.
std::string serialized(const std::vector<parsev1::Chunk>& chunks) {
  parsev1::ChunkDocumentResponse response;
  for (const auto& chunk : chunks) *response.add_chunks() = chunk;
  std::string bytes;
  {
    google::protobuf::io::StringOutputStream sink(&bytes);
    google::protobuf::io::CodedOutputStream stream(&sink);
    stream.SetSerializationDeterministic(true);
    if (!response.SerializeToCodedStream(&stream)) {
      throw std::runtime_error("chunk list serialization failed");
    }
  }
  return bytes;
}

}  // namespace

void verify_chunking_is_byte_identical_across_runs_and_threads() {
  const docv1::Document document = field_guide();
  const OffsetTable offsets = offsets_for(document);
  ChunkOptions options;
  options.include_raw_text = true;
  const std::string reference =
      serialized(chunk_hierarchical(document, offsets, options, "guide.pdf"));
  require(!reference.empty(), "the fixture must chunk to something");
  for (int run = 0; run < 3; ++run) {
    require_eq(serialized(chunk_hierarchical(document, offsets, options, "guide.pdf")),
               reference, "hierarchical chunking is not reproducible across runs");
  }

  parsev1::HybridChunkerOptions hybrid;
  hybrid.set_max_tokens(12);
  hybrid.set_include_raw_text(true);
  const std::string hybrid_reference =
      serialized(run_hybrid(document, offsets, hybrid, "guide.pdf"));

  std::vector<std::string> hierarchical_results(4);
  std::vector<std::string> hybrid_results(4);
  std::vector<std::thread> workers;
  for (int worker = 0; worker < 4; ++worker) {
    workers.emplace_back([&, worker] {
      hierarchical_results[static_cast<std::size_t>(worker)] =
          serialized(chunk_hierarchical(document, offsets, options, "guide.pdf"));
      hybrid_results[static_cast<std::size_t>(worker)] =
          serialized(run_hybrid(document, offsets, hybrid, "guide.pdf"));
    });
  }
  for (auto& worker : workers) worker.join();
  for (int worker = 0; worker < 4; ++worker) {
    require_eq(hierarchical_results[static_cast<std::size_t>(worker)], reference,
               "hierarchical chunking is not reproducible across threads");
    require_eq(hybrid_results[static_cast<std::size_t>(worker)], hybrid_reference,
               "hybrid chunking is not reproducible across threads");
  }
}

void verify_rich_heading_text_from_single_child() {
  docv1::Document document = new_document();
  add_title(&document, "Guide");
  add_empty_section_with_text_child(&document, "Birds of the field", 1);
  add_paragraph(&document, "Sparrows are small.", 1);
  const auto chunks = chunk_hierarchical(document, {}, {}, "guide.pdf");
  const auto* sparrows = find_chunk(chunks, "Sparrows are small");
  require(sparrows != nullptr, "the paragraph must chunk");
  require(headings_of(*sparrows) == std::vector<std::string>({"Guide", "Birds of the field"}),
          "an empty heading with one text child uses that child as heading context (#924)");
  for (const auto& chunk : chunks) {
    require(chunk.text() != "Birds of the field",
            "the rich-heading child must not emit a chunk of its own");
  }

  // Own text wins over a child.
  docv1::Document own = new_document();
  add_title(&own, "Guide");
  add_section(&own, "Mammals", 1);
  // Attach a child that would otherwise be used; own text must win.
  {
    auto* header = own.mutable_texts(1)->mutable_section_header();
    const std::string child_ref = next_text_ref(own);
    fill_base(own.add_texts()->mutable_text()->mutable_base(), child_ref, "Ignored child", 0);
    header->mutable_base()->add_children()->set_ref(child_ref);
  }
  add_paragraph(&own, "Bears hibernate.", 1);
  const auto own_chunks = chunk_hierarchical(own, {}, {}, "guide.pdf");
  const auto* bears = find_chunk(own_chunks, "Bears hibernate");
  require(bears != nullptr, "own-text paragraph must chunk");
  require(headings_of(*bears) == std::vector<std::string>({"Guide", "Mammals"}),
          "a heading with its own text keeps that text even with a child");
}

void verify_heading_trail_shadows_and_pops() {
  const docv1::Document document = field_guide();
  const auto chunks = chunk_hierarchical(document, {}, {}, "guide.pdf");
  const auto* sparrows = find_chunk(chunks, "Sparrows are small");
  require(sparrows != nullptr, "the paragraph must chunk");
  require(headings_of(*sparrows) == std::vector<std::string>({"Field Guide", "Birds"}),
          "a paragraph carries the trail in force where it was emitted");

  const auto* twigs = find_chunk(chunks, "Twigs and grass");
  require(twigs != nullptr, "the nested-section paragraph must chunk");
  require(headings_of(*twigs) ==
              std::vector<std::string>({"Field Guide", "Birds", "Nests"}),
          "a deeper heading extends the trail");

  const auto* table = find_chunk(chunks, "Sparrow, Weight");
  require(table != nullptr, "the table must chunk");
  require(headings_of(*table) == std::vector<std::string>({"Field Guide", "Mammals"}),
          "a heading pops every recorded level at or below its own");

  for (const auto& chunk : chunks) {
    require(chunk.text() != "Birds" && chunk.text() != "Field Guide",
            "headings never emit chunks of their own");
    require_eq(chunk.rules_digest(), "grparse-hier/2",
               "every hierarchical chunk carries the hierarchical digest");
  }
  for (int index = 0; index < static_cast<int>(chunks.size()); ++index) {
    require_eq(chunks[static_cast<std::size_t>(index)].chunk_index(), index,
               "chunk_index is the emission ordinal");
  }
}

void verify_list_group_consumes_its_items() {
  const docv1::Document document = field_guide();
  const auto chunks = chunk_hierarchical(document, {}, {}, "guide.pdf");
  const auto* list = find_chunk(chunks, "- nests");
  require(list != nullptr, "the list group must chunk");
  require_eq(list->text(), "- nests\n- songs", "unordered list serialization");
  require_eq(static_cast<int>(list->doc_items().size()), 3,
             "the list chunk consumes the group and both items");
  require_eq(list->doc_items(0), "#/groups/0", "the group leads its own doc items");
  for (const auto& chunk : chunks) {
    require(chunk.text() != "nests" && chunk.text() != "songs",
            "a consumed list item never chunks on its own");
  }

  docv1::Document ordered = new_document();
  add_list(&ordered, true, {"first", "second", "third"});
  const auto ordered_chunks = chunk_hierarchical(ordered, {}, {}, "list.pdf");
  require_eq(static_cast<int>(ordered_chunks.size()), 1, "one chunk per list group");
  require_eq(ordered_chunks.front().text(), "1. first\n2. second\n3. third",
             "an ordered list numbers by actual index");
}

void verify_pages_items_and_offsets_propagate() {
  const docv1::Document document = field_guide();
  const OffsetTable offsets = offsets_for(document);
  const auto chunks = chunk_hierarchical(document, offsets, {}, "guide.pdf");

  const auto* sparrows = find_chunk(chunks, "Sparrows are small");
  require(sparrows != nullptr, "the paragraph must chunk");
  require(sparrows->has_start_offset() && sparrows->has_end_offset(),
          "a text chunk with an offset entry reports its span");
  const auto entry = offsets.at(sparrows->doc_items(0));
  require(static_cast<std::uint64_t>(sparrows->start_offset()) == entry.start &&
              static_cast<std::uint64_t>(sparrows->end_offset()) == entry.end,
          "the span is the item's own entry");
  require_eq(sparrows->page_numbers(0), 1, "the chunk carries the item's page");
  // The typed map carries the keys with their types, plus the source
  // document's identity when the origin states it.
  require(sparrows->typed_metadata().at("min_confidence").kind_case() ==
                  parsev1::ScalarValue::kDoubleValue &&
              std::abs(sparrows->typed_metadata().at("min_confidence").double_value() - 0.94) <
                  1e-6,
          "the lowest collector confidence rides typed, as a double");
  require(sparrows->typed_metadata().at("text_source").kind_case() ==
                  parsev1::ScalarValue::kStringValue &&
              sparrows->typed_metadata().at("text_source").string_value() == "digital",
          "the offset table's source rides typed, as a string");
  require(sparrows->text_source() == parsev1::CHUNK_TEXT_SOURCE_DIGITAL,
          "the offset table's source rides as the enum field too");
  require(!sparrows->typed_metadata().contains("binary_hash") &&
              !sparrows->typed_metadata().contains("mimetype"),
          "an origin without a hash or mimetype stamps neither");
  docv1::Document with_origin = document;
  with_origin.mutable_origin()->set_binary_hash(0xFFFFFFFFFFFFFFF0ULL);
  with_origin.mutable_origin()->set_mimetype("application/pdf");
  const auto origin_chunks = chunk_hierarchical(with_origin, offsets, {}, "guide.pdf");
  const auto* stamped = find_chunk(origin_chunks, "Sparrows are small");
  require(stamped != nullptr, "the paragraph must chunk with an origin too");
  const auto& typed = stamped->typed_metadata();
  require(std::abs(typed.at("min_confidence").double_value() - 0.94) < 1e-6,
          "typed min_confidence is the item's confidence as a double");
  require_eq(typed.at("text_source").string_value(), "digital",
             "typed text_source names the source");
  require(typed.at("binary_hash").uint_value() == 0xFFFFFFFFFFFFFFF0ULL,
          "the chunk names its document's origin hash, above int64 range intact");
  require_eq(typed.at("mimetype").string_value(), "application/pdf",
             "the chunk names its document's mimetype");

  const auto* list = find_chunk(chunks, "- nests");
  require(list != nullptr, "the list must chunk");
  require(list->has_start_offset(), "a list chunk spans its items");
  require(static_cast<std::uint64_t>(list->start_offset()) ==
              offsets.at(list->doc_items(1)).start &&
          static_cast<std::uint64_t>(list->end_offset()) ==
              offsets.at(list->doc_items(2)).end,
          "the list span is the union of its items' entries");
  require(std::abs(list->typed_metadata().at("min_confidence").double_value() - 0.62) < 1e-6,
          "the list reports the lowest confidence of its items");

  // A single missing entry withdraws the whole span rather than reporting a
  // partial one.
  OffsetTable partial = offsets;
  partial.erase(list->doc_items(2));
  const auto partial_chunks = chunk_hierarchical(document, partial, {}, "guide.pdf");
  const auto* partial_list = find_chunk(partial_chunks, "- nests");
  require(partial_list != nullptr, "the list still chunks without its entries");
  require(!partial_list->has_start_offset() && !partial_list->has_end_offset(),
          "a chunk with one item missing its entry reports no span at all");

  const auto no_offsets = chunk_hierarchical(document, {}, {}, "guide.pdf");
  for (const auto& chunk : no_offsets) {
    require(!chunk.has_start_offset() && !chunk.has_end_offset(),
            "a document with no offset table yields no invented spans");
    require(!chunk.typed_metadata().contains("text_source") &&
                chunk.text_source() == parsev1::CHUNK_TEXT_SOURCE_UNSPECIFIED,
            "text_source is reported only when the offset table provides it");
  }
}

void verify_mixed_text_source_is_reported() {
  docv1::Document document = new_document();
  const std::string first = add_paragraph(&document, "one", 1);
  const std::string second = add_paragraph(&document, "two", 1);
  std::vector<std::string> items;
  add_list(&document, false, {"a", "b"}, 1, &items);
  OffsetTable offsets;
  offsets[first] = OffsetEntry{0, 3, parsev1::TEXT_SOURCE_DIGITAL_PDF};
  offsets[second] = OffsetEntry{4, 7, parsev1::TEXT_SOURCE_OCR};
  offsets[items.at(0)] = OffsetEntry{8, 9, parsev1::TEXT_SOURCE_DIGITAL_PDF};
  offsets[items.at(1)] = OffsetEntry{10, 11, parsev1::TEXT_SOURCE_OCR};
  const auto chunks = chunk_hierarchical(document, offsets, {}, "mix.pdf");
  require(chunks.size() == 3, "one chunk per paragraph plus the list");
  const auto source_of = [&chunks](const std::string& text) {
    const auto* chunk = find_chunk(chunks, text);
    require(chunk != nullptr, "the chunk must exist: " + text);
    return std::pair{chunk->typed_metadata().at("text_source").string_value(),
                     chunk->text_source()};
  };
  require(source_of("one") == std::pair{std::string("digital"),
                                        parsev1::CHUNK_TEXT_SOURCE_DIGITAL},
          "a digital-only chunk");
  require(source_of("two") == std::pair{std::string("ocr"), parsev1::CHUNK_TEXT_SOURCE_OCR},
          "an OCR-only chunk");
  require(source_of("- a") == std::pair{std::string("mixed"), parsev1::CHUNK_TEXT_SOURCE_MIXED},
          "a chunk spanning both sources");
}

void verify_non_body_layers_are_skipped() {
  docv1::Document document = new_document();
  add_paragraph(&document, "body text");
  const std::string hidden = add_paragraph(&document, "page footer");
  const int index = std::stoi(hidden.substr(std::string("#/texts/").size()));
  document.mutable_texts(index)->mutable_text()->mutable_base()->set_content_layer(
      docv1::CONTENT_LAYER_FURNITURE);
  const auto chunks = chunk_hierarchical(document, {}, {}, "d.pdf");
  require_eq(static_cast<int>(chunks.size()), 1, "only the body layer chunks");
  require_eq(chunks.front().text(), "body text", "the body item survives");
}

void verify_chunk_spans_are_ordered_and_disjoint() {
  const docv1::Document document = field_guide();
  const OffsetTable offsets = offsets_for(document);
  const auto chunks = chunk_hierarchical(document, offsets, {}, "guide.pdf");
  bool seen = false;
  std::int64_t previous_end = 0;
  int spanned = 0;
  for (const auto& chunk : chunks) {
    if (!chunk.has_start_offset()) continue;
    ++spanned;
    require(chunk.start_offset() < chunk.end_offset(), "a span is half-open and non-empty");
    if (seen) {
      require(chunk.start_offset() >= previous_end,
              "chunk spans must not overlap and must run in document order");
    }
    previous_end = chunk.end_offset();
    seen = true;
  }
  require(spanned >= 4, "the fixture must exercise several spanned chunks");
}

void verify_wordish_token_counts() {
  const struct {
    const char* text;
    int expected;
  } cases[] = {
      {"", 0},
      {"   \n\t ", 0},
      {"hello", 1},
      {"hello world", 2},
      {"  spaced   out  ", 2},
      {"hello, world!", 4},
      {"don't", 3},
      {"3.14", 3},
      {"a-b", 3},
      {"naive cafe", 2},
      {"na\xC3\xAFve caf\xC3\xA9", 2},
      {"\xCE\x95\xCE\xBB\xCE\xBB\xCE\xB7\xCE\xBD\xCE\xB9\xCE\xBA\xCE\xAC", 1},
      {"\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xD0\xBC\xD0\xB8\xD1\x80", 2},
      {"\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 3},
      {"\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xA7\xE3\x81\x99", 5},
      {"\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF world", 6},
      {"a\xC2\xA0"
       "b",
       2},
      {"\xE2\x86\x92", 1},
      {"one\ntwo\nthree", 3},
  };
  for (const auto& [text, expected] : cases) {
    require_eq(count_tokens(text), expected,
               std::string("wordish/1 count of [") + text + "]");
  }
}

// What a list item holds rides inside its list: a sub-list under the item
// (docling-core's canonical nesting) and a paragraph under it both join the
// list chunk, and a picture inside the list chunks on its own after it.
void verify_list_items_carry_their_children() {
  docv1::Document document = new_document();
  std::vector<std::string> items;
  const std::string outer = add_list(&document, false, {"apples", "pears"}, 0, &items);
  const int pears = std::stoi(items[1].substr(std::string("#/texts/").size()));

  const std::string inner_ref = "#/groups/" + std::to_string(document.groups_size());
  auto* inner = document.add_groups();
  inner->set_self_ref(inner_ref);
  inner->set_label(docv1::GROUP_LABEL_ORDERED_LIST);
  inner->mutable_parent()->set_ref(items[1]);
  document.mutable_texts(pears)->mutable_list_item()->mutable_base()->add_children()->set_ref(
      inner_ref);
  for (const char* text : {"conference", "williams"}) {
    const std::string ref = next_text_ref(document);
    auto* item = document.add_texts()->mutable_list_item();
    fill_base(item->mutable_base(), ref, text, 0);
    item->mutable_base()->mutable_parent()->set_ref(inner_ref);
    item->mutable_base()->set_label(docv1::DOC_ITEM_LABEL_LIST_ITEM);
    document.mutable_groups(1)->add_children()->set_ref(ref);
  }
  const std::string note = next_text_ref(document);
  fill_base(document.add_texts()->mutable_text()->mutable_base(), note, "Both ripen late.", 0);
  document.mutable_texts(pears)->mutable_list_item()->mutable_base()->add_children()->set_ref(note);

  const std::string caption = next_text_ref(document);
  fill_base(document.add_texts()->mutable_text()->mutable_base(), caption, "A pear tree.", 0);
  document.mutable_texts(document.texts_size() - 1)->mutable_text()->mutable_base()->set_label(
      docv1::DOC_ITEM_LABEL_CAPTION);
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->mutable_parent()->set_ref(outer);
  picture->add_captions()->set_ref(caption);
  document.mutable_groups(0)->add_children()->set_ref("#/pictures/0");

  const auto chunks = chunk_hierarchical(document, {}, {}, "list.pdf");
  require_eq(static_cast<int>(chunks.size()), 2, "the list chunks, then the picture inside it");
  require_eq(chunks[0].text(), "- apples\n- pears\n1. conference\n2. williams\nBoth ripen late.",
             "a list item's sub-list and paragraph follow its line");
  require(std::ranges::find(chunks[0].doc_items(), inner_ref) != chunks[0].doc_items().end() &&
              std::ranges::find(chunks[0].doc_items(), note) != chunks[0].doc_items().end(),
          "the nested group and the paragraph are the list chunk's items");
  require_eq(chunks[1].text(), "A pear tree.", "the picture inside the list keeps its caption");
  require(chunks[0].rules_digest() == "grparse-hier/2", "the walk's rules moved to hier/2");
}

// A walk nested past the cap leaves the deep subtree out instead of
// overflowing the stack.
void verify_deep_nesting_is_bounded() {
  docv1::Document document = new_document();
  add_paragraph(&document, "shallow");
  std::string parent = "#/body";
  for (int level = 0; level < 2000; ++level) {
    const std::string ref = "#/groups/" + std::to_string(document.groups_size());
    auto* group = document.add_groups();
    group->set_self_ref(ref);
    group->set_label(level % 2 == 0 ? docv1::GROUP_LABEL_SECTION : docv1::GROUP_LABEL_LIST);
    group->mutable_parent()->set_ref(parent);
    if (level == 0) {
      document.mutable_body()->add_children()->set_ref(ref);
    } else {
      document.mutable_groups(level - 1)->add_children()->set_ref(ref);
    }
    parent = ref;
  }
  const std::string deep = next_text_ref(document);
  fill_base(document.add_texts()->mutable_text()->mutable_base(), deep, "deep", 0);
  document.mutable_groups(document.groups_size() - 1)->add_children()->set_ref(deep);
  parsev1::RenderOmissions omissions;
  const auto chunks = chunk_hierarchical(document, {}, {}, "deep.html", &omissions);
  require(find_chunk(chunks, "shallow") != nullptr, "the shallow paragraph chunks");
  require(find_chunk(chunks, "deep") == nullptr, "the subtree past the cap is left out");
  // The caller is told, with the group the missing subtree hangs from: the
  // walk follows 256 levels, and group k sits k + 2 levels down.
  require_eq(omissions.subtrees_too_deep(), 1, "the subtree left out is counted");
  require_eq(omissions.too_deep_refs_size(), 1, "and named");
  require_eq(omissions.too_deep_refs(0), "#/groups/255",
             "by the group at which the walk stopped");

  parsev1::RenderOmissions hybrid_omissions;
  std::vector<parsev1::Chunk> hybrid_chunks;
  require(chunk_hybrid(document, {}, hybrid_options(64), "deep.html", &hybrid_chunks,
                       &hybrid_omissions)
              .ok(),
          "the hybrid chunker runs");
  require_eq(hybrid_omissions.SerializeAsString(), omissions.SerializeAsString(),
             "the hybrid chunker reports what its walk left out the same way");
}

// Key-value and form items hold graph cells, which text/1 has no form for:
// they contribute no chunk, and the chunk list counts and names them so
// that no chunk is not mistaken for no content. One on a layer the chunker
// leaves out anyway is not counted, and neither is a reference that names
// no item.
void verify_items_without_a_chunk_form_are_counted() {
  docv1::Document document = new_document();
  add_paragraph(&document, "before");
  auto* key_value = document.add_key_value_items();
  key_value->set_self_ref("#/key_value_items/0");
  key_value->mutable_graph()->add_cells()->set_text("Name");
  document.mutable_body()->add_children()->set_ref("#/key_value_items/0");
  auto* furniture = document.add_key_value_items();
  furniture->set_self_ref("#/key_value_items/1");
  furniture->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  document.mutable_body()->add_children()->set_ref("#/key_value_items/1");
  auto* form = document.add_form_items();
  form->set_self_ref("#/form_items/0");
  form->mutable_graph()->add_cells()->set_text("Signature");
  document.mutable_body()->add_children()->set_ref("#/form_items/0");
  document.mutable_body()->add_children()->set_ref("#/form_items/7");
  add_paragraph(&document, "after");

  parsev1::RenderOmissions omissions;
  const auto chunks = chunk_hierarchical(document, {}, {}, "form.pdf", &omissions);
  require_eq(static_cast<int>(chunks.size()), 2, "only the two paragraphs chunk");
  require_eq(omissions.items_not_serialized(), 2, "the key-value and the form item are counted");
  require_eq(omissions.not_serialized_refs_size(), 2, "and named");
  require_eq(omissions.not_serialized_refs(0), "#/key_value_items/0", "the key-value item");
  require_eq(omissions.not_serialized_refs(1), "#/form_items/0", "the form item");
  require(omissions.tables_cut() == 0 && omissions.subtrees_too_deep() == 0,
          "nothing else was left out");
}

}  // namespace chunking_test

