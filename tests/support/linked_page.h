// A page set in Helvetica that was read without its links, the links that the
// file has for it, and what the two have to come to. Test-only.
#ifndef GRPARSE_TESTS_SUPPORT_LINKED_PAGE_H
#define GRPARSE_TESTS_SUPPORT_LINKED_PAGE_H

#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "chunking/token_counter.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_catalog.h"
#include "render/display_width.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace grparse_test::linked_page {

namespace docv1 = ai::pipestream::document::v1;

// The file measures a letter page in points up from its bottom, and the
// render of it in pixels down from its top.
inline constexpr double kPointsWide = 612;
inline constexpr double kPointsHigh = 792;
inline constexpr double kPixelsWide = 1700;
inline constexpr double kPixelsHigh = 2200;
inline constexpr double kScale = kPixelsWide / kPointsWide;

// The pages are set in Helvetica, in lines of so many points. These are the
// widths of its letters in thousandths of that, from the space to the tilde.
inline constexpr double kLine = 12;
inline constexpr std::array<int, 95> kHelvetica = {
    278, 278, 355, 556, 556,  889, 667, 191, 333, 333, 389, 584, 278, 333, 278, 278,
    556, 556, 556, 556, 556,  556, 556, 556, 556, 556, 278, 278, 584, 584, 584, 556,
    1015, 667, 667, 722, 722, 667, 611, 778, 722, 278, 500, 667, 556, 833, 722, 778,
    667, 778, 722, 667, 611,  722, 667, 944, 667, 667, 611, 278, 278, 278, 469, 556,
    333, 556, 556, 500, 556,  556, 278, 556, 556, 222, 222, 500, 222, 833, 556, 556,
    556, 556, 333, 500, 278,  556, 500, 722, 500, 500, 500, 334, 260, 334, 584};
inline constexpr double kLeft = 72;
inline constexpr double kTop = 100;

inline const std::string kFirst = "https://example.invalid/first";
inline const std::string kSecond = "https://example.invalid/second";
inline const std::string kThird = "https://example.invalid/third";

// A place on the page, in points down from its top.
struct Place {
  double left = 0;
  double top = 0;
  double right = 0;
  double bottom = 0;
};

// A piece of a text as it was read: some words and where they stand.
struct Piece {
  std::string text;
  Place place;
};

// How wide a text is in print, in points.
inline double width_of(const std::string& text) {
  int width = 0;
  for (const char32_t code : grparse::chunking::decode_utf8(text)) {
    // Two for a Chinese letter, none for an accent and for the joiner in a word.
    constexpr std::array<int, 3> kOther = {0, 556, 1000};
    width += code >= U' ' && code <= U'~' ? kHelvetica[code - U' ']
                                          : kOther.at(grparse::render::code_point_width(code));
  }
  return width * kLine / 1000;
}

// A line of print, read in one piece.
inline Piece line(const std::string& text, double top = kTop, double left = kLeft) {
  return {text, {left, top, left + width_of(text), top + kLine}};
}

// Where the line has `words`, looked for from byte `from` on.
inline Place under(const Piece& line, const std::string& words, size_t from = 0) {
  const size_t at = line.text.find(words, from);
  require(at != std::string::npos, "the line has \"" + words + "\"");
  const double left = line.place.left + width_of(line.text.substr(0, at));
  return {left, line.place.top, left + width_of(words), line.place.bottom};
}

// The same line, read word by word.
inline std::vector<Piece> words_of(const Piece& line) {
  std::vector<Piece> words;
  for (size_t at = 0; at < line.text.size();) {
    const size_t end = std::min(line.text.find(' ', at), line.text.size());
    if (end > at) {
      const std::string word = line.text.substr(at, end - at);
      words.push_back({word, under(line, word, at)});
    }
    at = end + 1;
  }
  return words;
}

inline docv1::Document page_as_read(int pages = 1, double wide = kPointsWide,
                                    double high = kPointsHigh) {
  docv1::Document document = base_document("linked.pdf");
  for (int page = 1; page <= pages; ++page) {
    add_page(&document, page, wide * kScale, high * kScale)->set_unit("px");
  }
  return document;
}

inline void set_place(const Place& place, docv1::BoundingBox* box) {
  box->set_l(place.left * kScale);
  box->set_t(place.top * kScale);
  box->set_r(place.right * kScale);
  box->set_b(place.bottom * kScale);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
}

inline docv1::ProvenanceItem* add_place(docv1::TextItemBase* base, const Place& place, int start,
                                        int end, int page = 1) {
  docv1::ProvenanceItem* prov = base->add_prov();
  prov->set_page_no(page);
  set_place(place, prov->mutable_bbox());
  prov->mutable_charspan()->set_start(start);
  prov->mutable_charspan()->set_end(end);
  return prov;
}

inline docv1::TextItemBase* add_words(docv1::Document* document, const std::string& text) {
  add_paragraph(document, "#/body", text);
  return grparse::mutable_text_base_of(document->mutable_texts(document->texts_size() - 1));
}

// A table of one cell.
inline docv1::TableData* add_one_cell(docv1::Document* document, const Piece& read) {
  docv1::TableItem* table = add_table(document, "#/body");
  table->add_prov()->set_page_no(1);
  docv1::TableData* data = table->mutable_data();
  docv1::TableCell* cell = add_cell(data, nullptr, read.text, false, 0, 0);
  set_place(read.place, cell->mutable_bbox());
  *data->add_grid()->add_cells() = *cell;
  return data;
}

// A paragraph read in these pieces, with a space between each two.
inline docv1::TextItemBase* add_read(docv1::Document* document, const std::vector<Piece>& pieces) {
  std::string text;
  for (const Piece& piece : pieces) text += (text.empty() ? "" : " ") + piece.text;
  docv1::TextItemBase* base = add_words(document, text);
  int start = 0;
  for (const Piece& piece : pieces) {
    const int end = start + static_cast<int>(grparse::chunking::codepoint_length(piece.text));
    add_place(base, piece.place, start, end);
    start = end + 1;
  }
  return base;
}

// A link of the file: its rectangle, and an address or "#3" for page 3.
struct Link {
  Place place;
  std::string to = kFirst;
  int page = 1;
};

inline std::vector<grparse::PdfHyperlinkRegion> in_the_file(const std::vector<Link>& links,
                                                            double page_high = kPointsHigh) {
  std::vector<grparse::PdfHyperlinkRegion> regions;
  for (const Link& link : links) {
    grparse::PdfHyperlinkRegion region;
    region.page_no = link.page;
    region.bbox.set_l(link.place.left);
    region.bbox.set_t(page_high - link.place.top);
    region.bbox.set_r(link.place.right);
    region.bbox.set_b(page_high - link.place.bottom);
    region.bbox.set_coord_origin(docv1::COORD_ORIGIN_BOTTOMLEFT);
    if (link.to.starts_with('#')) {
      region.dest_page_no = std::stoi(link.to.substr(1));
    } else {
      region.uri = link.to;
    }
    regions.push_back(std::move(region));
  }
  return regions;
}

// What the inspector says about the pages, whose text it read otherwise.
inline docv1::Document inspected(int pages = 1, double wide = kPointsWide,
                                 double high = kPointsHigh) {
  docv1::Document document = base_document("linked.pdf");
  for (int page = 1; page <= pages; ++page) {
    add_page(&document, page, wide, high)->set_unit("pt");
  }
  return document;
}

inline void lend(const std::vector<Link>& links, docv1::Document* document,
                 double wide = kPointsWide, double high = kPointsHigh) {
  grparse::lend_pdf_catalog(inspected(document->pages_size(), wide, high),
                            in_the_file(links, high), document);
}

// The links of a text or a table cell as "words -> where they lead", in the
// order they stand.
template <typename Home>
std::vector<std::string> links_of(const Home& home) {
  const std::vector<char32_t> letters = grparse::chunking::decode_utf8(home.text());
  std::vector<std::string> links;
  for (const docv1::InlineSpan& span : home.spans()) {
    if (!span.has_target() && !span.has_hyperlink()) continue;
    links.push_back(grparse::chunking::encode_utf8(letters.data() + span.range().start(),
                                                   letters.data() + span.range().end()) +
                    " -> " + (span.has_target() ? span.target().ref() : span.hyperlink()));
  }
  return links;
}

template <typename Home>
void require_links(const Home& home, const std::vector<std::string>& expected,
                   const std::string& what) {
  const std::vector<std::string> links = links_of(home);
  std::string shown;
  for (const std::string& link : links) shown += "\n  " + link;
  require(links == expected, what + ", but \"" + home.text() + "\" has:" + shown);
}

// Lends links to a page with one text and checks them; the text comes in the
// pieces given.
inline void require_lent(const std::vector<Piece>& pieces, const std::vector<Link>& links,
                         const std::vector<std::string>& expected, const std::string& what) {
  docv1::Document document = page_as_read();
  const docv1::TextItemBase* text = add_read(&document, pieces);
  lend(links, &document);
  require_links(*text, expected, what);
}

// The same for a line that was read word by word, and for one read whole.
inline void require_lent(const Piece& line, const std::vector<Link>& links,
                         const std::vector<std::string>& expected, const std::string& what) {
  require_lent(words_of(line), links, expected, what + ", read word by word");
  require_lent(std::vector{line}, links, expected, what + ", read in one piece");
}

}  // namespace grparse_test::linked_page

#endif  // GRPARSE_TESTS_SUPPORT_LINKED_PAGE_H
