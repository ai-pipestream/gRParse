// A turboembed server's chunk answer as gRParse chunks
// (src/chunking/turbo_chunk_map.h): which items, headings, captions, pages
// and offsets each chunk gets, what is left out and said to be, and that an
// answer that cannot be read is a failure with its reason and never a
// partial result.

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "../src/chunking/turbo_chunk_map.h"
#include "chunking/common.h"
#include "support/check.h"
#include "support/fake_turbo_chunks.h"

namespace {

using chunking_test::add_paragraph;
using chunking_test::add_picture;
using chunking_test::add_section;
using chunking_test::add_table;
using chunking_test::add_title;
using chunking_test::new_document;
using chunking_test::offsets_for;
using grparse::chunking::map_turbo_chunks;
using grparse::chunking::OffsetTable;
using grparse::chunking::TurboChunks;
using grparse::chunking::WorkChunk;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::TurboAnswerBuilder;
namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace turbo = grparse_test::turbo;

std::string joined(const std::vector<std::string>& values) {
  std::string out;
  for (const std::string& value : values) out += (out.empty() ? "" : " | ") + value;
  return out;
}

void require_code(const grpc::Status& status, grpc::StatusCode want, const std::string& what) {
  require_equal(static_cast<int>(status.error_code()), static_cast<int>(want),
                what + " (status code; message: " + status.error_message() + ")");
}

TurboChunks mapped(const turbo::TypedDocumentResult& answer, const docv1::Document& document,
                   parsev1::RenderOmissions* omissions = nullptr) {
  TurboChunks chunks;
  const OffsetTable offsets = offsets_for(document);
  const grpc::Status status = map_turbo_chunks(answer, document, offsets, {}, &chunks, omissions);
  require(status.ok(), "the answer maps: " + status.error_message());
  require_equal(chunks.work.size(), chunks.counted.size(), "one count for each chunk");
  return chunks;
}

// A title, two sections and three paragraphs, the last with letters of
// more than one byte.
docv1::Document report() {
  docv1::Document document = new_document();
  add_title(&document, "Annual Report");                    // #/texts/0
  add_section(&document, "Results", 1);                     // #/texts/1
  add_paragraph(&document, "Revenue grew. Costs fell.", 1);  // #/texts/2
  add_paragraph(&document, "Outlook is stable.", 2);         // #/texts/3
  add_section(&document, "Risks", 1);                       // #/texts/4
  add_paragraph(&document, "Señor Müller résumé naïve.", 3);  // #/texts/5
  return document;
}

// The answer's text for `document`: its text items a blank line apart, one
// item row each.
TurboAnswerBuilder laid_out(const docv1::Document& document) {
  TurboAnswerBuilder builder;
  for (int index = 0; index < document.texts_size(); ++index) {
    const auto& item = document.texts(index);
    const auto& base = item.has_title()            ? item.title().base()
                       : item.has_section_header() ? item.section_header().base()
                                                   : item.text().base();
    if (index > 0) builder.between("\n\n");
    builder.item("#/texts/" + std::to_string(index), base.text());
  }
  return builder;
}

void verify_chunks_carry_their_items_headings_pages_and_offsets() {
  const docv1::Document document = report();
  const OffsetTable offsets = offsets_for(document);
  TurboAnswerBuilder builder = laid_out(document);
  builder.chunk(0, builder.size(), 40, false, 1);  // the parent of the leaves
  builder.chunk_over(0, 2, 12).chunk_over(3, 3, 5);
  builder.chunk(builder.start_of(4), builder.end_of(5), 300, true);
  const TurboChunks chunks = mapped(builder.build(), document);
  require_equal(chunks.work.size(), std::size_t{3}, "the leaves are chunks, the parent is not");

  const WorkChunk& first = chunks.work[0];
  require_equal(first.text, "Annual Report\n\nResults\n\nRevenue grew. Costs fell.",
                "a chunk's text is the answer's text over its span");
  require_equal(joined(first.doc_items), "#/texts/0 | #/texts/1 | #/texts/2",
                "its items are the ones its span covers, in order");
  require(first.headings.empty(), "the headings a chunk begins with are not repeated beside it");
  require(first.pages == std::set<int>{1}, "its pages are its items' pages");
  require(first.offsets_known && first.offsets_complete &&
              first.start == offsets.at("#/texts/0").start &&
              first.end == offsets.at("#/texts/2").end,
          "its offsets run from its first item to its last in the document's text");
  require_equal(chunks.counted[0].num_tokens, 12, "the token count is the server's");
  require(!chunks.counted[0].over_budget, "a chunk within the budget is not marked");

  const WorkChunk& second = chunks.work[1];
  require_equal(joined(second.headings), "Annual Report | Results",
                "a chunk under headings carries the trail in force");
  require(second.pages == std::set<int>{2} && second.start == offsets.at("#/texts/3").start,
          "and its own page and place");

  const WorkChunk& third = chunks.work[2];
  require_equal(joined(third.headings), "Annual Report",
                "a chunk that begins with a section header keeps the trail above it");
  require_equal(third.text, "Risks\n\nSeñor Müller résumé naïve.", "with the header in its text");
  require(chunks.counted[2].over_budget && chunks.counted[2].num_tokens == 300,
          "a chunk the server could not cut to the budget says so");
}

void verify_a_cut_inside_an_item_is_placed_by_code_points() {
  docv1::Document document = new_document();
  add_paragraph(&document, "Señor Müller résumé. Naïve café señal.");
  const OffsetTable offsets = offsets_for(document);
  TurboAnswerBuilder builder = laid_out(document);
  const std::size_t cut = std::string("Señor Müller résumé.").size();  // 20 code points
  builder.chunk(0, cut, 8).chunk(cut + 1, builder.size(), 9);
  const TurboChunks chunks = mapped(builder.build(), document);
  require_equal(chunks.work.size(), std::size_t{2}, "one item cut in two is two chunks");
  require_equal(chunks.work[1].text, "Naïve café señal.", "the second holds the rest");
  require(chunks.work[0].offsets_known && chunks.work[0].offsets_complete &&
              chunks.work[0].start == 0 && chunks.work[0].end == 20,
          "a cut inside an item is counted in code points, not bytes");
  require(chunks.work[1].start == 21 && chunks.work[1].end == offsets.at("#/texts/0").end,
          "and the second chunk starts after the blank it skipped");
  require_equal(joined(chunks.work[1].doc_items), "#/texts/0", "both name the item");
}

void verify_blanks_the_server_took_off_do_not_move_the_offsets() {
  docv1::Document document = new_document();
  add_paragraph(&document, "  Padded first. Then second.  ");
  TurboAnswerBuilder builder;
  builder.item("#/texts/0", "Padded first. Then second.");
  builder.chunk(0, 13, 4).chunk(14, builder.size(), 4);
  const TurboChunks chunks = mapped(builder.build(), document);
  require(chunks.work[0].offsets_complete && chunks.work[0].start == 2 &&
              chunks.work[0].end == 15,
          "positions count the blanks the document's own text begins with");
  require(chunks.work[1].start == 16 && chunks.work[1].end == 28, "for every piece of the item");
}

void verify_text_that_is_not_the_documents_has_no_offsets() {
  docv1::Document document = new_document();
  add_paragraph(&document, "The figures were restated in March.");
  TurboAnswerBuilder builder;
  builder.item("#/texts/0", "The figures were re-stated in March.");
  builder.chunk(0, 11, 4).chunk(12, builder.size(), 6);
  const TurboChunks chunks = mapped(builder.build(), document);
  require(!chunks.work[0].offsets_complete && !chunks.work[1].offsets_complete,
          "a cut inside text that differs from the document's is not given a position");
  require_equal(joined(chunks.work[0].doc_items), "#/texts/0", "the item is still named");
}

void verify_a_table_is_named_once_with_its_caption() {
  docv1::Document document = new_document();
  const std::string caption = add_paragraph(&document, "Table 1: revenue by quarter", 4);
  const std::string table =
      add_table(&document, {{{"Quarter", true}, {"Revenue", true}}, {{"Q1"}, {"10"}}}, {caption}, 4);
  const std::string picture_caption = add_paragraph(&document, "Figure 1: the trend", 5);
  const std::string picture = add_picture(&document, {picture_caption}, 5);
  TurboAnswerBuilder builder;
  builder.item(caption, "Table 1: revenue by quarter").between("\n\n");
  builder.item(table, "Quarter", "table").between(" | ").item(table, "Revenue", "table");
  builder.between("\n").item(table, "Q1", "table").between(" | ").item(table, "10", "table");
  builder.between("\n\n").item(picture, "Figure 1: the trend", "picture");
  builder.chunk(builder.start_of(0), builder.end_of(4), 14);
  builder.chunk(builder.start_of(5), builder.end_of(5), 6);
  const TurboChunks chunks = mapped(builder.build(), document);
  require_equal(joined(chunks.work[0].doc_items), caption + " | " + table,
                "a table whose cells are rows of their own is one item of the chunk");
  require_equal(joined(chunks.work[0].captions), "Table 1: revenue by quarter",
                "and brings its caption");
  require(chunks.work[0].pages == std::set<int>{4}, "and its page");
  require_equal(joined(chunks.work[1].doc_items), picture, "a picture's text names the picture");
  require_equal(joined(chunks.work[1].captions), "Figure 1: the trend", "with its caption");
}

void verify_furniture_chunks_are_left_out_and_missing_items_are_reported() {
  docv1::Document document = new_document();
  add_paragraph(&document, "The body says this.");
  add_paragraph(&document, "The server passed this one over.");
  const std::string footer = add_paragraph(&document, "Page 1 of 9");
  document.mutable_texts(2)->mutable_text()->mutable_base()->set_content_layer(
      docv1::CONTENT_LAYER_FURNITURE);
  TurboAnswerBuilder builder;
  builder.item("#/texts/0", "The body says this.").between("\n\n");
  builder.item(footer, "Page 1 of 9", "page_footer", true);
  builder.chunk_over(0, 0, 6).chunk_over(1, 1, 5);
  parsev1::RenderOmissions omissions;
  const TurboChunks chunks = mapped(builder.build(), document, &omissions);
  require_equal(chunks.work.size(), std::size_t{1}, "a chunk of furniture alone is not a chunk");
  require_equal(chunks.work[0].text, "The body says this.", "the body chunk stays");
  require_equal(omissions.items_not_serialized(), 1, "a body item no chunk covers is counted");
  require_equal(omissions.not_serialized_refs(0), "#/texts/1", "and named");

  // The document's own layer counts too, whatever the server marked.
  document.mutable_texts(0)->mutable_text()->mutable_base()->set_content_layer(
      docv1::CONTENT_LAYER_INVISIBLE);
  require(mapped(builder.build(), document).work.empty(),
          "a chunk of an item the Document keeps out of the body is left out too");
  document.mutable_texts(0)->mutable_text()->mutable_base()->set_content_layer(
      docv1::CONTENT_LAYER_BODY);

  // Marks the server laid between items, with no text of the document.
  TurboAnswerBuilder ruled;
  ruled.item("#/texts/0", "The body says this.").between("\n\n");
  const std::size_t rows = ruled.size();
  ruled.between("| | |\n\n| | |").between("\n\n");
  ruled.item("#/texts/1", "The server passed this one over.");
  ruled.chunk_over(0, 0, 6).chunk(rows, rows + 12, 8).chunk_over(1, 1, 8);
  const TurboChunks marks = mapped(ruled.build(), document);
  require(marks.work.size() == 2 && marks.work[1].text == "The server passed this one over.",
          "a chunk that covers no item of the document is not a chunk of it");

  TurboAnswerBuilder mixed;
  mixed.item("#/texts/0", "The body says this.").between("\n\n");
  mixed.item("#/texts/1", "The server passed this one over.").between("\n\n");
  mixed.item(footer, "Page 1 of 9", "page_footer", true);
  mixed.chunk(0, mixed.size(), 14);
  parsev1::RenderOmissions none;
  const TurboChunks kept = mapped(mixed.build(), document, &none);
  require_equal(kept.work.size(), std::size_t{1}, "a chunk with body text in it is kept whole");
  require_equal(none.ByteSizeLong(), std::size_t{0},
                "and omissions stay untouched when every body item is covered");
}

void verify_an_empty_document_has_no_chunks() {
  TurboAnswerBuilder builder;
  const TurboChunks chunks = mapped(builder.build(false), new_document());
  require(chunks.work.empty(), "no text, no chunks, and no item layer is needed for that");
}

// Each answer that cannot be read, and the status it must give.
void verify_an_unreadable_answer_is_a_failure() {
  const docv1::Document document = report();
  const OffsetTable offsets = offsets_for(document);
  TurboAnswerBuilder builder = laid_out(document);
  builder.chunk_over(0, 2, 12).chunk_over(3, 5, 9);
  const auto status_of = [&](const turbo::TypedDocumentResult& answer) {
    TurboChunks chunks;
    chunks.work.emplace_back();
    const grpc::Status status = map_turbo_chunks(answer, document, offsets, {}, &chunks, nullptr);
    require(status.ok() || chunks.work.size() == 1, "a failure leaves the output as it was");
    return status;
  };
  require(status_of(builder.build()).ok(), "the answer is sound before it is spoiled");

  require_code(status_of(builder.build(false)), grpc::StatusCode::FAILED_PRECONDITION,
               "chunks without the item layer are a server that is too old");

  turbo::TypedDocumentResult answer = builder.build();
  answer.set_offsets(turbo::OFFSET_MODE_CODE_POINT);
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "offsets in another unit");

  answer = builder.build();
  answer.mutable_layers()->DeleteSubrange(1, 1);
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "no chunk layer");

  answer = builder.build();
  answer.mutable_layers(1)->set_status(turbo::LAYER_WIRE_STATUS_FAILED);
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "a chunk layer that failed");

  answer = builder.build();
  answer.mutable_layers(1)->mutable_annotations(1)->mutable_spans(0)->set_end(
      static_cast<std::uint32_t>(builder.size() + 1));
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "a chunk past the end of the text");

  answer = builder.build();
  const std::uint32_t inside = static_cast<std::uint32_t>(builder.start_of(5) + 3);  // in "ñ"
  answer.mutable_layers(1)->mutable_annotations(1)->mutable_spans(0)->set_end(inside);
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "a chunk that ends inside a letter");

  answer = builder.build();
  answer.mutable_layers(1)->mutable_annotations(1)->mutable_spans(0)->set_start(3);
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "two chunks over the same text");

  answer = builder.build();
  answer.mutable_layers(1)->mutable_annotations(0)->clear_spans();
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "a chunk without a span");

  answer = builder.build();
  answer.mutable_layers(0)->mutable_annotations(2)->mutable_source_item()->clear_self_ref();
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "an item that names nothing");

  answer = builder.build();
  answer.mutable_layers(1)->mutable_annotations(0)->mutable_sentence();
  require_code(status_of(answer), grpc::StatusCode::INTERNAL, "a chunk row that is no chunk");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("turbo-chunk-map-test", "passed", {
      verify_chunks_carry_their_items_headings_pages_and_offsets,
      verify_a_cut_inside_an_item_is_placed_by_code_points,
      verify_blanks_the_server_took_off_do_not_move_the_offsets,
      verify_text_that_is_not_the_documents_has_no_offsets,
      verify_a_table_is_named_once_with_its_caption,
      verify_furniture_chunks_are_left_out_and_missing_items_are_reported,
      verify_an_empty_document_has_no_chunks,
      verify_an_unreadable_answer_is_a_failure,
  });
}
