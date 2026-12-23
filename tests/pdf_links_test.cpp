// Links lent from the pdf inspector to a page read by the layout pipeline:
// the inspector measures in points up from the bottom of the page, the
// pipeline in the render's pixels down from its top, and the two agree on the
// letters of a page but not on its spaces, hyphens and ligatures. A link has
// to end up on the words somebody linked and nowhere else.

#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "chunking/token_counter.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_catalog.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using namespace grparse_test;

namespace {

// A letter page in the inspector's points, and the render of it.
constexpr double kPointsWide = 612;
constexpr double kPointsHigh = 792;
constexpr double kPixelsWide = 1700;
constexpr double kPixelsHigh = 2200;

struct Rect {
  double left = 0;
  double top = 0;
  double right = 0;
  double bottom = 0;
};

// The part of the page `text` stands on in `whole`, in code points.
std::pair<int, int> range_of(const std::string& whole, const std::string& text, size_t from = 0) {
  const size_t at = whole.find(text, from);
  require(at != std::string::npos, "the fixture has \"" + text + "\"");
  const int start = static_cast<int>(grparse::chunking::codepoint_length(whole.substr(0, at)));
  return {start, start + static_cast<int>(grparse::chunking::codepoint_length(text))};
}

docv1::Document inspector_page() {
  docv1::Document document = base_document("linked.pdf");
  add_page(&document, 1, kPointsWide, kPointsHigh)->set_unit("pt");
  return document;
}

docv1::Document layout_page() {
  docv1::Document document = base_document("linked.pdf");
  add_page(&document, 1, kPixelsWide, kPixelsHigh)->set_unit("px");
  return document;
}

docv1::TextItemBase* base_at(docv1::Document* document, int index) {
  return grparse::mutable_text_base_of(document->mutable_texts(index));
}

// A paragraph of the inspector's page; `place` is given down from the top.
docv1::TextItemBase* inspector_text(docv1::Document* document, const std::string& text,
                                    Rect place) {
  add_paragraph(document, "#/body", text);
  docv1::TextItemBase* base = base_at(document, document->texts_size() - 1);
  add_prov(base->mutable_prov(), 1, place.left, kPointsHigh - place.top, place.right,
           kPointsHigh - place.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  return base;
}

// The same for the render, where `place` is given in the inspector's points.
docv1::TextItemBase* layout_text(docv1::Document* document, const std::string& text, Rect place) {
  constexpr double kScale = kPixelsWide / kPointsWide;
  add_paragraph(document, "#/body", text);
  docv1::TextItemBase* base = base_at(document, document->texts_size() - 1);
  docv1::ProvenanceItem* prov =
      add_prov(base->mutable_prov(), 1, place.left * kScale, place.top * kScale,
               place.right * kScale, place.bottom * kScale);
  prov->mutable_charspan()->set_start(0);
  prov->mutable_charspan()->set_end(
      static_cast<int>(grparse::chunking::codepoint_length(text)));
  return base;
}

docv1::InlineSpan* link_words(docv1::TextItemBase* base, std::pair<int, int> range) {
  docv1::InlineSpan* span = base->add_spans();
  span->mutable_range()->set_start(range.first);
  span->mutable_range()->set_end(range.second);
  return span;
}

// The links of an item as "words -> where they lead", in the order they stand.
std::vector<std::string> links_of(const docv1::BaseTextItem& item) {
  const docv1::TextItemBase* base = grparse::text_base_of(item);
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(base->text());
  std::vector<std::string> links;
  for (const docv1::InlineSpan& span : base->spans()) {
    links.push_back(grparse::chunking::encode_utf8(points.data() + span.range().start(),
                                                   points.data() + span.range().end()) +
                    " -> " + (span.has_target() ? span.target().ref() : span.hyperlink()));
  }
  return links;
}

void require_links(const docv1::BaseTextItem& item, const std::vector<std::string>& expected,
                   const std::string& what) {
  const std::vector<std::string> links = links_of(item);
  std::string shown;
  for (const std::string& link : links) shown += "\n  " + link;
  require(links == expected, what + ", but the item has:" + shown);
}

constexpr Rect kNearTop{72, 90, 540, 130};
// As far from the bottom of the page as kNearTop is from its top.
constexpr Rect kNearBottom{72, 662, 540, 702};

// A paragraph with three links near the top of the page, and one without any
// at the same distance from its bottom.
struct LinkedPage {
  docv1::Document inspector = inspector_page();
  docv1::Document layout = layout_page();

  LinkedPage() {
    const std::string read =
        "As shown in Table 2, the e\xEF\xAC\x80"
        "ect is stronger than the one reported in [12] and [13].";
    docv1::TextItemBase* base = inspector_text(&inspector, read, kNearTop);
    link_words(base, range_of(read, "Table 2"))->mutable_target()->set_ref("#/pages/4");
    link_words(base, range_of(read, "[12]"))->set_hyperlink("https://example.invalid/12");
    link_words(base, range_of(read, "[13]"))->set_hyperlink("https://example.invalid/13");
    inspector_text(&inspector, "Nobody linked a word of this.", kNearBottom);

    layout_text(&layout,
                "As shown in Table  2 , the effect is stronger than the one re-\n"
                "ported in [12] and [13].",
                kNearTop);
    layout_text(&layout, "Nobody linked a word of this.", kNearBottom);
  }
};

const std::vector<std::string> kThreeLinks = {"Table  2 -> #/pages/4",
                                              "[12] -> https://example.invalid/12",
                                              "[13] -> https://example.invalid/13"};

void a_link_goes_on_the_words_it_was_put_on() {
  LinkedPage page;
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  require_links(page.layout.texts(1), {}, "a text at the mirrored place has no link");
  require_links(page.layout.texts(0), kThreeLinks, "each link is on its own words");
  require(!grparse::text_base_of(page.layout.texts(0))->has_hyperlink(),
          "a paragraph with a linked word is not a link itself");
}

void a_streamed_page_gets_the_same_links() {
  LinkedPage page;
  parsev1::PageData streamed;
  streamed.set_page_number(1);
  *streamed.mutable_page_meta() = page.layout.pages().at(1);
  *streamed.mutable_texts() = page.layout.texts();
  grparse::apply_pdf_catalog_to_page(grparse::catalog_from_inspector_document(page.inspector),
                                     &streamed);
  require_links(streamed.texts(1), {}, "a text at the mirrored place has no link");
  require_links(streamed.texts(0), kThreeLinks, "each link is on its own words");
}

void lending_twice_adds_nothing() {
  LinkedPage page;
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  require_links(page.layout.texts(0), kThreeLinks, "a link stands once on its words");
}

void what_stands_around_the_words_tells_two_of_them_apart() {
  const std::string text = "See [1] for the method. The numbers in [1] are older.";
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, text, kNearTop);
  link_words(base, range_of(text, "[1]", text.find("numbers")))
      ->set_hyperlink("https://example.invalid/1");

  docv1::Document layout = layout_page();
  layout_text(&layout, text, kNearTop);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {"[1] -> https://example.invalid/1"}, "one link");
  require_equal(grparse::text_base_of(layout.texts(0))->spans(0).range().start(),
                range_of(text, "[1]", text.find("numbers")).first, "it is on the second [1]");
}

void words_the_page_has_twice_are_not_guessed_at() {
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, "Download", kNearTop);
  link_words(base, {0, 8})->set_hyperlink("https://example.invalid/file");

  docv1::Document layout = layout_page();
  layout_text(&layout, "Download", kNearTop);
  layout_text(&layout, "Download", kNearBottom);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {}, "neither of two equal texts is linked");
  require_links(layout.texts(1), {}, "neither of two equal texts is linked");
}

void words_inside_longer_ones_are_not_the_same() {
  docv1::Document inspector = inspector_page();
  link_words(inspector_text(&inspector, "Table 2", kNearTop), {0, 7})
      ->set_hyperlink("https://example.invalid/table");
  link_words(inspector_text(&inspector, "art", kNearBottom), {0, 3})
      ->set_hyperlink("https://example.invalid/art");

  docv1::Document layout = layout_page();
  layout_text(&layout, "Table 23", kNearTop);
  layout_text(&layout, "A party", kNearBottom);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {}, "Table 23 is not Table 2");
  require_links(layout.texts(1), {}, "a party is not art");
}

void a_text_that_is_one_link_is_a_link_itself() {
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, "example.invalid/data", kNearTop);
  link_words(base, {0, 20})->set_hyperlink("https://example.invalid/data");
  base->set_hyperlink("https://example.invalid/data");

  docv1::Document layout = layout_page();
  layout_text(&layout, "example.invalid/data", kNearTop);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {"example.invalid/data -> https://example.invalid/data"},
                "the words are linked");
  require_equal(grparse::text_base_of(layout.texts(0))->hyperlink(),
                std::string("https://example.invalid/data"), "and so is the text");
}

void a_picture_is_found_by_its_place() {
  docv1::Document inspector = inspector_page();
  docv1::PictureItem* logo = add_picture(&inspector, "#/body", "");
  add_prov(logo->mutable_prov(), 1, kNearTop.left, kPointsHigh - kNearTop.top, kNearTop.right,
           kPointsHigh - kNearTop.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  logo->set_hyperlink("https://example.invalid/home");

  constexpr double kScale = kPixelsWide / kPointsWide;
  docv1::Document layout = layout_page();
  for (const Rect& place : {kNearTop, kNearBottom}) {
    add_prov(add_picture(&layout, "#/body", "")->mutable_prov(), 1, place.left * kScale,
             place.top * kScale, place.right * kScale, place.bottom * kScale);
  }
  grparse::lend_pdf_catalog(inspector, &layout);
  require(!layout.pictures(1).has_hyperlink(), "the picture at the mirrored place has no link");
  require_equal(layout.pictures(0).hyperlink(), std::string("https://example.invalid/home"),
                "the picture at the same place has it");
}

// The box of a picture's first page says nothing about its second.
void a_picture_on_two_pages_is_linked_by_its_place_on_the_page_of_the_link() {
  docv1::Document inspector = inspector_page();
  add_page(&inspector, 2, kPointsWide, kPointsHigh)->set_unit("pt");
  docv1::PictureItem* logo = add_picture(&inspector, "#/body", "");
  add_prov(logo->mutable_prov(), 2, kNearTop.left, kPointsHigh - kNearTop.top, kNearTop.right,
           kPointsHigh - kNearTop.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  logo->set_hyperlink("https://example.invalid/home");

  constexpr double kScale = kPixelsWide / kPointsWide;
  docv1::Document layout = layout_page();
  add_page(&layout, 2, kPixelsWide, kPixelsHigh)->set_unit("px");
  for (const auto& [first, second] : {std::pair{kNearBottom, kNearTop}, {kNearTop, kNearBottom}}) {
    docv1::PictureItem* picture = add_picture(&layout, "#/body", "");
    int page_no = 0;
    for (const Rect& place : {first, second}) {
      add_prov(picture->mutable_prov(), ++page_no, place.left * kScale, place.top * kScale,
               place.right * kScale, place.bottom * kScale);
    }
  }
  grparse::lend_pdf_catalog(inspector, &layout);
  require_equal(layout.pictures(0).hyperlink(), std::string("https://example.invalid/home"),
                "the picture whose place on page 2 is the link's has it");
  require(!layout.pictures(1).has_hyperlink(), "its place on page 1 gives no picture the link");
}

}  // namespace

int main() {
  return run_test_main("pdf links", "links stand on the words they were put on",
                       {a_link_goes_on_the_words_it_was_put_on, a_streamed_page_gets_the_same_links,
                        lending_twice_adds_nothing,
                        what_stands_around_the_words_tells_two_of_them_apart,
                        words_the_page_has_twice_are_not_guessed_at,
                        words_inside_longer_ones_are_not_the_same,
                        a_text_that_is_one_link_is_a_link_itself, a_picture_is_found_by_its_place,
                        a_picture_on_two_pages_is_linked_by_its_place_on_the_page_of_the_link});
}
