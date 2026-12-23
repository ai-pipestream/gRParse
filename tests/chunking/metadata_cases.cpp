// What a chunk says of itself, and its place in the plain-text export.

#include "cases.h"
#include "common.h"

#include <cmath>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <string>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/pdf_form_widgets.h"
#include "../../src/chunking/chunker.h"
#include "../../src/chunking/token_counter.h"
#include "../../src/render/renderer_base.h"
#include "support/check.h"

namespace chunking_test {

void verify_chunk_key_names_bytes_options_build_rules_and_position() {
  docv1::Document document = new_document();
  add_paragraph(&document, "first");
  add_paragraph(&document, "second");
  const auto anonymous = chunk_hierarchical(document, {}, {}, "d.txt");
  require(anonymous.front().producer().empty() && anonymous.front().chunk_key().empty(),
          "a document with no parse identity gets no producer and no key");

  document.mutable_origin()->set_binary_hash(0xabcULL);
  auto* identity = document.mutable_parse();
  identity->set_producer("grparse-9.9.9-cpu");
  identity->set_build("b");
  identity->set_settings_digest("s");
  identity->set_options_digest("o");
  const auto chunks = chunk_hierarchical(document, {}, {}, "d.txt");
  require(chunks.size() == 2, "one chunk per paragraph");
  require_eq(chunks[0].producer(), "grparse-9.9.9-cpu", "the chunk names the producing build");
  // SHA-256 of "16:0000000000000abc17:grparse-9.9.9-cpu1:b1:s1:o14:grparse-hier/21:0".
  // Fixed on purpose: a change here re-keys every stored vector.
  require_eq(chunks[0].chunk_key(),
             "209ede7cf5d68c5ed4dd53307e06f71590e3418988be0cf0331496343a607169",
             "the key digests bytes, identity, rules and position");
  require_eq(chunks[1].chunk_key(),
             "727e4fd3abf5dc45be0568f3be60b8637fa1904ef941dc5bb1acd5750811ce87",
             "the position tells sibling chunks apart");

  const auto rekeyed = [&document](auto&& change) {
    docv1::Document changed = document;
    change(changed.mutable_parse());
    return chunk_hierarchical(changed, {}, {}, "d.txt").front().chunk_key();
  };
  require(rekeyed([](docv1::ParseIdentity* p) { p->set_build("c"); }) != chunks[0].chunk_key(),
          "another build re-keys the chunk");
  require(rekeyed([](docv1::ParseIdentity* p) { p->set_settings_digest("t"); }) !=
              chunks[0].chunk_key(),
          "other server settings re-key the chunk");
  require(rekeyed([](docv1::ParseIdentity* p) { p->set_options_digest("p"); }) !=
              chunks[0].chunk_key(),
          "other options re-key the chunk");
  require(rekeyed([](docv1::ParseIdentity* p) { p->clear_build(); }).empty(),
          "an incomplete identity gives no key");

  std::vector<parsev1::Chunk> hybrid;
  require(chunk_hybrid(document, {}, hybrid_options(64), "d.txt", &hybrid).ok(),
          "hybrid chunking succeeds");
  require(hybrid.front().chunk_key().size() == 64 &&
              hybrid.front().chunk_key() != chunks[0].chunk_key(),
          "the hybrid rules key the chunk apart from the hierarchical one");

  document.mutable_origin()->set_binary_hash(0);
  require(chunk_hierarchical(document, {}, {}, "d.txt").front().chunk_key().empty(),
          "without the source bytes' hash there is no key");
}

namespace {

void set_language(docv1::Document* document, const std::string& ref, const std::string& raw,
                  docv1::HumanLanguageLabel code) {
  const int index = std::stoi(ref.substr(std::string("#/texts/").size()));
  auto* language = document->mutable_texts(index)->mutable_text()->mutable_base()
                       ->mutable_meta()->mutable_language();
  if (!raw.empty()) language->set_code_raw(raw);
  language->set_code(code);
}

std::string language_key(const parsev1::Chunk& chunk) {
  const auto typed = chunk.typed_metadata().find("language");
  if (typed == chunk.typed_metadata().end()) return {};
  require(typed->second.kind_case() == parsev1::ScalarValue::kStringValue,
          "typed_metadata reports the language as a string");
  return typed->second.string_value();
}

}  // namespace

// Both chunkers write the chunk's metadata typed: typed_metadata carries
// min_confidence as a double, text_source and language as strings, beside
// the text_source enum field.
void verify_chunk_metadata_is_typed_only() {
  docv1::Document document = new_document();
  document.mutable_source_meta()->set_language("en");
  const std::string scanned = add_paragraph(&document, "scanned words", 1);
  set_confidence(&document, scanned, 0.5);
  OffsetTable offsets;
  offsets[scanned] = OffsetEntry{0, 13, parsev1::TEXT_SOURCE_OCR};
  std::vector<parsev1::Chunk> hybrid;
  require(chunk_hybrid(document, offsets, hybrid_options(64), "scan.pdf", &hybrid).ok(),
          "hybrid chunking succeeds");
  const auto hierarchical = chunk_hierarchical(document, offsets, {}, "scan.pdf");
  for (const std::vector<parsev1::Chunk>* chunks :
       std::initializer_list<const std::vector<parsev1::Chunk>*>{&hierarchical, &hybrid}) {
    require(chunks->size() == 1, "one paragraph, one chunk");
    const parsev1::Chunk& chunk = chunks->front();
    const auto& typed = chunk.typed_metadata();
    require(typed.contains("min_confidence") &&
                typed.at("min_confidence").kind_case() == parsev1::ScalarValue::kDoubleValue &&
                std::abs(typed.at("min_confidence").double_value() - 0.5) < 1e-9,
            "min_confidence is a double");
    require(typed.contains("text_source") &&
                typed.at("text_source").kind_case() == parsev1::ScalarValue::kStringValue &&
                typed.at("text_source").string_value() == "ocr",
            "text_source is a string");
    require(typed.contains("language") &&
                typed.at("language").kind_case() == parsev1::ScalarValue::kStringValue &&
                typed.at("language").string_value() == "en",
            "language is a string");
    require(chunk.text_source() == parsev1::CHUNK_TEXT_SOURCE_OCR,
            "the enum field names the same source");
  }
}

void verify_chunk_language_is_the_declared_one() {
  // No declaration anywhere: no key.
  docv1::Document bare = new_document();
  add_paragraph(&bare, "plain words");
  require(language_key(chunk_hierarchical(bare, {}, {}, "d.txt").front()).empty(),
          "a document that declares no language gets no language key");

  // The document's declaration covers items without their own.
  docv1::Document declared = new_document();
  declared.mutable_source_meta()->set_language("fr-CA");
  add_paragraph(&declared, "bonjour");
  const std::string german = add_paragraph(&declared, "guten Tag");
  set_language(&declared, german, "", docv1::HUMAN_LANGUAGE_LABEL_DE);
  const std::string english = add_paragraph(&declared, "hello");
  set_language(&declared, english, "en-GB", docv1::HUMAN_LANGUAGE_LABEL_EN);
  const auto chunks = chunk_hierarchical(declared, {}, {}, "d.docx");
  require(chunks.size() == 3, "one chunk per paragraph");
  require_eq(language_key(chunks[0]), "fr-CA", "an untagged item speaks the document's language");
  require_eq(language_key(chunks[1]), "de", "an enum-only tag reports its lowercase subtag");
  require_eq(language_key(chunks[2]), "en-GB", "the raw tag wins over the enum");

  // A merged chunk reports a language only when its items agree.
  std::vector<parsev1::Chunk> merged;
  require(chunk_hybrid(declared, {}, hybrid_options(64), "d.docx", &merged).ok(),
          "hybrid chunking succeeds");
  require(merged.size() == 1, "three short peers merge");
  require(language_key(merged.front()).empty(), "a chunk mixing languages reports none");

  // Tags come out in canonical case; a malformed raw tag falls back to the
  // enum, and a malformed document tag counts as none.
  docv1::Document cased = new_document();
  cased.mutable_source_meta()->set_language("zh_hant_tw");
  add_paragraph(&cased, "unmarked");
  const std::string shouting = add_paragraph(&cased, "loud");
  set_language(&cased, shouting, "EN-us", docv1::HUMAN_LANGUAGE_LABEL_EN);
  const std::string broken = add_paragraph(&cased, "broken");
  set_language(&cased, broken, "en--US", docv1::HUMAN_LANGUAGE_LABEL_PT);
  const std::string private_use = add_paragraph(&cased, "private");
  set_language(&cased, private_use, "de-x-Klingon", docv1::HUMAN_LANGUAGE_LABEL_UNSPECIFIED);
  const auto cased_chunks = chunk_hierarchical(cased, {}, {}, "d.docx");
  require(cased_chunks.size() == 4, "one chunk per paragraph");
  require_eq(language_key(cased_chunks[0]), "zh-Hant-TW",
             "'_' reads as '-', a script is title case and a region upper case");
  require_eq(language_key(cased_chunks[1]), "en-US", "the primary subtag is lower case");
  require_eq(language_key(cased_chunks[2]), "pt", "a malformed raw tag falls back to the enum");
  require_eq(language_key(cased_chunks[3]), "de-x-klingon",
             "subtags after a singleton stay lower case");
  docv1::Document garbage = new_document();
  garbage.mutable_source_meta()->set_language("1234");
  add_paragraph(&garbage, "words");
  require(language_key(chunk_hierarchical(garbage, {}, {}, "d.txt").front()).empty(),
          "a malformed document language counts as none");

  // A chunk with no text item takes the document's language.
  docv1::Document tabled = new_document();
  tabled.mutable_source_meta()->set_language("es");
  add_table(&tabled, {{{"a", false, false}, {"b", false, false}}});
  const auto table_chunks = chunk_hierarchical(tabled, {}, {}, "d.xlsx");
  require(!table_chunks.empty(), "the table chunks");
  require_eq(language_key(table_chunks.front()), "es",
             "a table chunk speaks the document's declared language");
}

namespace {

// The text stream the derived table indexes, rebuilt the way the plain-text
// export writes it: text items in arena order, a newline between each and
// what was already written.
std::string export_stream(const docv1::Document& document) {
  std::string text;
  for (const auto& item : document.texts()) {
    const std::string* body = nullptr;
    if (item.has_code()) {
      body = &item.code().text();
    } else if (const auto* base = grparse::render::text_base(item)) {
      body = &base->text();
    }
    if (body == nullptr) continue;
    if (!text.empty()) text.push_back('\n');
    text.append(*body);
  }
  return text;
}

std::string slice_code_points(const std::string& text, std::uint64_t start, std::uint64_t end) {
  const auto points = grparse::chunking::decode_utf8(text);
  require(end <= points.size() && start <= end, "a row stays inside the stream");
  return grparse::chunking::encode_utf8(points.data() + start, points.data() + end);
}

// One AcroForm page as the PDF backend reports it: a filled text field and a
// ticked check box, folded by the same code the parse path runs
// (fold_pdf_form_widgets), so the tree is the one a real form produces:
// body -> field region -> field item -> key text, value text.
docv1::Document form_document() {
  namespace pdfv1 = ai::protomolt::parse::pdf::v1;
  docv1::Document document = new_document();
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(612);
  page.mutable_size()->set_height(792);
  add_paragraph(&document, "Please complete the form.", 1);

  grparse::PdfPageWidgets widgets;
  widgets.page_number = 1;
  widgets.page_info.set_width_pts(612);
  widgets.page_info.set_height_pts(792);
  pdfv1::FormField name;
  name.set_kind(pdfv1::FORM_FIELD_KIND_TEXT);
  name.set_name("customer_name");
  name.set_alternate_name("Customer name");
  name.set_value("Jordan Example");
  name.mutable_rect()->set_x0(300);
  name.mutable_rect()->set_y0(300);
  name.mutable_rect()->set_x1(450);
  name.mutable_rect()->set_y1(320);
  pdfv1::FormField agree;
  agree.set_kind(pdfv1::FORM_FIELD_KIND_CHECK_BOX);
  agree.set_name("agree");
  agree.set_alternate_name("I agree to the terms");
  agree.set_value("Yes");
  agree.set_appearance_state("/Yes");
  agree.mutable_rect()->set_x0(300);
  agree.mutable_rect()->set_y0(250);
  agree.mutable_rect()->set_x1(315);
  agree.mutable_rect()->set_y1(265);
  widgets.fields = {name, agree};
  grparse::fold_pdf_form_widgets({widgets}, "grpc-pdfium", &document);
  return document;
}

}  // namespace

// A filled-in form's field names and values are body text: every one of
// them must land in a chunk, or the form's content is never embedded.
void verify_form_fields_chunk_their_keys_and_values() {
  const docv1::Document document = form_document();
  require(document.field_regions_size() == 1 && document.field_items_size() == 2,
          "the fold must produce one region with two field items");
  const auto chunks = chunk_hierarchical(document, {}, {}, "form.pdf");
  for (const std::string expected :
       {"Please complete the form.", "Customer name", "Jordan Example", "I agree to the terms",
        "Yes"}) {
    require(find_chunk(chunks, expected) != nullptr,
            "no chunk carries the form text \"" + expected + "\"");
  }
  // Each field text is its own item, so the chunk points back at it.
  const auto* value = find_chunk(chunks, "Jordan Example");
  require(value->doc_items_size() == 1 && value->doc_items(0).starts_with("#/texts/"),
          "a field value's chunk references the value's text item");
}

// A field region the producer put on another layer stays out, like any
// other subtree: descending into fields must not bypass the layer rule.
void verify_form_fields_outside_the_body_layer_do_not_chunk() {
  docv1::Document document = form_document();
  document.mutable_field_regions(0)->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  const auto chunks = chunk_hierarchical(document, {}, {}, "form.pdf");
  require(find_chunk(chunks, "Jordan Example") == nullptr &&
              find_chunk(chunks, "Customer name") == nullptr,
          "a field region outside the body layer contributes no chunk");
  require(find_chunk(chunks, "Please complete the form.") != nullptr,
          "the body text beside it still chunks");
}

void verify_derived_offsets_index_the_text_export() {
  docv1::Document document = new_document();
  const std::string empty = add_paragraph(&document, "");
  const std::string title = add_title(&document, "Größe");
  const std::string body = add_paragraph(&document, "naïve café");
  const std::string code_ref = next_text_ref(document);
  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref(code_ref);
  code->set_text("x = 1");
  document.add_texts();  // no arm set: no row, no separator
  const std::string last = add_paragraph(&document, "end");

  const OffsetTable table = derive_offsets(document);
  require_eq(static_cast<int>(table.size()), 5, "every text arm gets one row");
  require(!table.contains("#/texts/4"), "an item with no text arm has no row");
  const std::string stream = export_stream(document);
  for (const auto& [ref, entry] : table) {
    require(entry.source == parsev1::TEXT_SOURCE_UNSPECIFIED,
            "a derived row claims no reading source");
  }
  require(table.at(empty).start == 0 && table.at(empty).end == 0,
          "a leading empty item sits at zero");
  require(table.at(title).start == 0,
          "a leading empty item adds no separator, as the export writes none");
  require_eq(slice_code_points(stream, table.at(title).start, table.at(title).end), "Größe",
             "spans count code points, not bytes");
  require_eq(slice_code_points(stream, table.at(body).start, table.at(body).end), "naïve café",
             "each row slices its own text out of the export");
  require_eq(slice_code_points(stream, table.at(code_ref).start, table.at(code_ref).end),
             "x = 1", "code items take part in the stream");
  require_eq(slice_code_points(stream, table.at(last).start, table.at(last).end), "end",
             "an armless item between two texts shifts nothing");
  require(table.at(last).end == grparse::chunking::decode_utf8(stream).size(),
          "the last row ends the stream");

  // Collector-folded documents have no CV rows at all; their chunks now get
  // spans from the derived table.
  const auto chunks = chunk_hierarchical(document, table, {}, "d.docx");
  bool spanned = false;
  for (const auto& chunk : chunks) spanned = spanned || chunk.has_start_offset();
  require(spanned, "chunks of a document without CV rows carry spans");
}

void verify_overlay_labels_only_matching_rows() {
  docv1::Document document = new_document();
  const std::string first = add_paragraph(&document, "one");
  const std::string second = add_paragraph(&document, "two");
  const std::string third = add_paragraph(&document, "three");
  OffsetTable table = derive_offsets(document);

  google::protobuf::RepeatedPtrField<parsev1::TextOffset> rows;
  auto* matching = rows.Add();
  matching->set_self_ref(first);
  matching->set_utf_start(0);
  matching->set_utf_end(3);
  matching->set_source(parsev1::TEXT_SOURCE_OCR);
  auto* moved = rows.Add();
  moved->set_self_ref(second);
  moved->set_utf_start(9);
  moved->set_utf_end(12);
  moved->set_source(parsev1::TEXT_SOURCE_DIGITAL_PDF);
  auto* unknown = rows.Add();
  unknown->set_self_ref("#/texts/99");
  unknown->set_source(parsev1::TEXT_SOURCE_OCR);
  overlay_sources(rows, &table);

  require(table.at(first).source == parsev1::TEXT_SOURCE_OCR,
          "a row naming the same item and span lends its source");
  require(table.at(second).source == parsev1::TEXT_SOURCE_UNSPECIFIED &&
              table.at(second).start == 4 && table.at(second).end == 7,
          "a row whose span disagrees labels nothing and moves nothing");
  require(!table.contains("#/texts/99"), "a row for an unknown item adds no entry");

  const auto wire = offset_rows(table);
  require(wire.size() == 3, "one wire row per entry");
  require(wire.Get(0).self_ref() == first && wire.Get(1).self_ref() == second &&
              wire.Get(2).self_ref() == third,
          "wire rows follow the stream, not the map's key order");
  require(wire.Get(0).source() == parsev1::TEXT_SOURCE_OCR &&
              wire.Get(1).source() == parsev1::TEXT_SOURCE_UNSPECIFIED,
          "the wire row carries the overlaid label");
}

// An empty or repeated self_ref cannot fold two items into one row: rows
// are keyed by arena position, and wire rows follow the arena even where
// starts tie ("#/texts/9" before "#/texts/10").
void verify_derived_offsets_key_by_arena_position() {
  docv1::Document document = new_document();
  for (int index = 0; index < 11; ++index) add_paragraph(&document, "");
  add_paragraph(&document, "tail");
  document.mutable_texts(3)->mutable_text()->mutable_base()->clear_self_ref();
  document.mutable_texts(4)->mutable_text()->mutable_base()->set_self_ref("#/texts/5");
  const OffsetTable table = derive_offsets(document);
  require_eq(static_cast<int>(table.size()), 12, "one row per text item, refs aside");
  require(table.contains("#/texts/3") && table.contains("#/texts/4"),
          "an empty and a duplicated self_ref still get their own rows");
  const auto wire = offset_rows(table);
  require(wire.size() == 12, "one wire row per item");
  for (int index = 0; index < wire.size(); ++index) {
    require_eq(wire.Get(index).self_ref(), std::format("#/texts/{}", index),
               "wire rows run in arena order, ties included");
  }
  require(wire.Get(11).utf_start() == 0 && wire.Get(11).utf_end() == 4,
          "a leading run of empty items adds no separator");
}

}  // namespace chunking_test

