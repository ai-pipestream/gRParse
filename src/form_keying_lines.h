#pragma once

// The printed lines of a text item on one page.
//
// A text item lists what it holds of a page in reading order, one
// provenance entry per piece (a word of the text layer, a recognized line):
// the piece's box and the span of the item's text it covers. The keying
// reads whole printed lines, so the pieces are put back together the way
// they were set: a piece continues the line of the piece before it when the
// two share at least half the lower one's height and the space between them
// is at most four character advances wide (the wider advance of the two,
// box width over characters), stepping back by no more than one. A wider
// space starts a new line: a column gutter, a dot leader's next dot, the
// label of the next box on the same row.
//
// "Before" is the order the page was set in, which the text layer keeps and
// a block's reading order does not: a margin note and the paragraph beside
// it are neighbours on the page and far apart in the page's own order. So
// where the backend sent the page's words (PageWords), lines are formed
// over them in their order, and an item's pieces are grouped by the line
// their word is on; where words of another item lie between two of them on
// that line, the item has two lines there, one on either side. Pieces the
// backend sent no word for (text recognized from a raster) fall back on the
// item's own order.

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "form_box_grid.h"
#include "form_keying/types.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// Whether the backend sent what the keying needs to measure a word as a
// printed line: the baseline and the font's ascent, descent and capital
// height, the ascent and capital height above zero and the descent not.
// A word without them is measured by its own box.
bool has_font_measures(const ai::protomolt::parse::pdf::v1::TextCell& cell);

struct PrintedLine {
  // The pieces' text, joined by single spaces.
  std::string text;
  // Around the pieces, on the rendered page.
  form_keying::Box box;
  // The pieces: positions in the item's provenance list, and the code
  // points of `text` each covers ({first, one past the last}). No spans for
  // an item read as one line.
  std::vector<int> pieces;
  std::vector<std::pair<int, int>> spans;
  // The line of the page's words the pieces are on, and the places of the
  // first and the last of them in the page's order; -1 when the backend
  // sent no word for them.
  int page_line = -1;
  int first_word = -1;
  int last_word = -1;
};

// The words of a page as the backend read them from the text layer, in the
// order it read them, formed into lines. A document made from page rasters
// places each word on whole pixels, which is too coarse to tell a dot
// leader's dots from the words of a line; these boxes are the text layer's
// own.
//
// A backend that forms the printed lines itself (TextCell.line) has the
// glyphs to measure the spaces between words exactly; its lines are taken
// as they are. A word it did not number joins by the space before it, as
// every word does from a backend that numbers none. A backend that sends the baseline and the font's measures
// (TextCell.baseline, ascent, descent, cap_height) gets each word measured
// from the height of the capitals down to the same share of the descent,
// the height the keying's distances are counted in; a font's full line box
// is about a third taller.
class PageWords {
 public:
  struct Word {
    // The box the keying measures (see below), and the box the backend
    // placed the word at.
    form_keying::Box box;
    form_keying::Box placed;
    // The line the word is on, and its place in the page's order.
    int line = 0;
    int order = 0;
  };

  PageWords() = default;
  PageWords(const std::vector<ai::protomolt::parse::pdf::v1::TextCell>& cells,
            const PageSpace& space);
  // The word `text` that the document places at `box`: the same text,
  // overlapping `box` best and by at least half of their union. nullptr
  // when the backend sent none.
  const Word* find(std::string_view text, const form_keying::Box& box) const;
  // The measured boxes of the lettered words that lie at least half inside
  // `box`, in the page's order: what is printed in a field's own box. Words
  // found in `value` are left out: the field's value painted into the page
  // is not printed on the form.
  std::vector<form_keying::Box> lettered_inside(const form_keying::Box& box,
                                                std::string_view value) const;

 private:
  std::map<std::string, std::vector<Word>, std::less<>> by_text_;
  // The lettered words, and where they lie: lettered_inside looks only at
  // the words near the box, so a page's fields cost what lies near them.
  struct Lettered {
    std::string text;
    form_keying::Box box;
    int order = 0;
  };
  std::vector<Lettered> lettered_;
  BoxGrid lettered_grid_;
};

// The lines of an item on `page`, in the order their first pieces come.
// `orig` and `text` are the item's two texts: spans count code points of
// `orig` (the text as printed, a list marker included) and of `text` when
// they do not fit `orig`. An item whose
// entries on the page carry no usable spans is one line: its text (`orig`
// when it has one) in the box around its entries. Entries without a box of
// positive area are left out; an item with none on the page has no lines.
std::vector<PrintedLine> printed_lines(
    const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::ProvenanceItem>& prov,
    const std::string& orig, const std::string& text, int page, const PageSpace& space,
    const PageWords& words = {});

// The box around an item's entries on `page`, on the rendered page; false
// when it has none there.
bool box_on_page(
    const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::ProvenanceItem>& prov,
    int page, const PageSpace& space, form_keying::Box* box);

// A box of the document's page space on the rendered page, and back.
form_keying::Box keying_box(const ai::pipestream::document::v1::BoundingBox& box,
                            const PageSpace& space);
ai::pipestream::document::v1::BoundingBox document_box(const form_keying::Box& box,
                                                       const PageSpace& space);

}  // namespace grparse::pdf_form
