#include "pdf_links.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "chunking/token_counter.h"
#include "grparse/arena_ref.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

namespace {

constexpr std::string_view kPagePrefix = "#/pages/";

// How many letters a stretch of text has that is looked for on a page, the
// surest first.
constexpr std::array<size_t, 3> kStretches = {12, 6, 3};

// How many characters around its words a link keeps: enough for the longest
// stretch on either side, with the spaces and signs between its letters.
constexpr size_t kContext = 48;

// A text as the letters and digits it holds. Two readings of one page agree on
// those and on little else: each spaces, hyphenates and writes ligatures its
// own way.
struct Letters {
  void add(std::string_view text) {
    for (const char32_t point : chunking::decode_utf8(text)) {
      add_letters_of(point);
      points.push_back(point);
    }
  }

  std::vector<char32_t> points;
  std::u32string folded;
  // The code point each letter comes from.
  std::vector<size_t> at;

  // Whether nothing stands between the letter and the one before it.
  bool follows_on(size_t letter) const {
    return letter > 0 && letter < at.size() && at[letter] - at[letter - 1] <= 1;
  }

 private:
  void add_letters_of(char32_t point) {
    constexpr std::array<std::u32string_view, 7> kLigatures = {U"ff",  U"fi", U"fl", U"ffi",
                                                               U"ffl", U"st", U"st"};
    if (point >= 0xFB00 && point <= 0xFB06) {
      for (const char32_t letter : kLigatures[point - 0xFB00]) put(letter);
    } else if (point >= U'A' && point <= U'Z') {
      put(point - U'A' + U'a');
    } else if (is_letter(point)) {
      put(point);
    }
  }

  // Past ASCII, everything but the Latin-1 signs, the general and the CJK
  // punctuation, and what stands for no character.
  static bool is_letter(char32_t point) {
    if (point < 0x80) return (point >= U'a' && point <= U'z') || (point >= U'0' && point <= U'9');
    return point > 0xBF && !(point >= 0x2000 && point <= 0x206F) &&
           !(point >= 0x3000 && point <= 0x303F) && point != 0xFEFF && point < 0xFFFD;
  }

  void put(char32_t letter) {
    folded.push_back(letter);
    at.push_back(points.size());
  }
};

// A letter of a page: which text, and which of its letters.
struct Place {
  size_t text = 0;
  size_t letter = 0;
};

// Where on a page each stretch of so many letters stands.
class Stretches {
 public:
  Stretches(const std::vector<Letters>& texts, size_t size) {
    for (size_t text = 0; text < texts.size(); ++text) {
      const std::u32string_view folded = texts[text].folded;
      for (size_t letter = 0; letter + size <= folded.size(); ++letter) {
        const auto [found, first] =
            places_.try_emplace(folded.substr(letter, size), Place{text, letter});
        if (!first) found->second.reset();
      }
    }
  }

  // Nothing when the page does not have it, or has it more than once.
  std::optional<Place> only_place(std::u32string_view letters) const {
    const auto found = places_.find(letters);
    return found == places_.end() ? std::nullopt : found->second;
  }

 private:
  std::unordered_map<std::u32string_view, std::optional<Place>> places_;
};

// Code points of one of a page's texts.
struct Words {
  size_t text = 0;
  size_t start = 0;
  size_t end = 0;
};

// The texts of one page, to find the words of another reading of it in.
class PageWords {
 public:
  explicit PageWords(const std::vector<docv1::TextItemBase*>& texts) : texts_(texts.size()) {
    for (size_t text = 0; text < texts.size(); ++text) texts_[text].add(texts[text]->text());
  }

  std::optional<Words> find(const PdfHyperlinkRegion& link) {
    Letters there;
    there.add(link.before);
    const size_t start = there.folded.size();
    const size_t start_point = there.points.size();
    there.add(link.words);
    const size_t end = there.folded.size();
    const size_t end_point = there.points.size();
    if (start == end) return std::nullopt;
    there.add(link.after);

    const std::u32string_view letters = there.folded;
    for (size_t step = 0; step < kStretches.size(); ++step) {
      const size_t size = kStretches[step];
      std::optional<Place> refused;
      for (size_t from = start - std::min(start, size);
           from <= end && from + size <= letters.size(); ++from) {
        std::optional<Place> place = stretches(step).only_place(letters.substr(from, size));
        if (!place.has_value() || place->letter + start < from) continue;
        place->letter = place->letter + start - from;
        if (refused.has_value() && refused->text == place->text &&
            refused->letter == place->letter) {
          continue;
        }
        const Letters& here = texts_[place->text];
        const size_t here_end = place->letter + (end - start);
        // A stretch that reaches past an end of the words shows what stands
        // there. One that does not leaves it open whether the page's word
        // goes on, as "Table 2" does in "Table 23".
        const bool starts = from < start || there.follows_on(start) ||
                            !here.follows_on(place->letter);
        const bool ends =
            from + size > end || there.follows_on(end) || !here.follows_on(here_end);
        if (starts && ends &&
            std::u32string_view(here.folded).substr(place->letter, end - start) ==
                letters.substr(start, end - start)) {
          return with_signs(there, {start, end}, {start_point, end_point}, *place);
        }
        refused = place;
      }
    }
    return std::nullopt;
  }

  // Whether the words hold every letter of their text.
  bool all_of_text(const Words& words) const {
    const Letters& text = texts_[words.text];
    return words.start <= text.at.front() && words.end > text.at.back();
  }

 private:
  // The words at `place`, with the brackets and signs the link has around its
  // letters where the page has them too.
  Words with_signs(const Letters& there, std::pair<size_t, size_t> letters,
                   std::pair<size_t, size_t> points, const Place& place) const {
    const Letters& here = texts_[place.text];
    Words words{place.text, here.at[place.letter],
                here.at[place.letter + (letters.second - letters.first) - 1] + 1};
    for (size_t point = there.at[letters.first];
         point > points.first && words.start > 0 &&
         here.points[words.start - 1] == there.points[point - 1];
         --point) {
      --words.start;
    }
    for (size_t point = there.at[letters.second - 1] + 1;
         point < points.second && words.end < here.points.size() &&
         here.points[words.end] == there.points[point];
         ++point) {
      ++words.end;
    }
    return words;
  }

  const Stretches& stretches(size_t step) {
    if (!stretches_[step].has_value()) stretches_[step].emplace(texts_, kStretches[step]);
    return *stretches_[step];
  }

  std::vector<Letters> texts_;
  std::array<std::optional<Stretches>, kStretches.size()> stretches_;
};

std::string page_ref(int page_no) { return std::string(kPagePrefix) + std::to_string(page_no); }

// The page an internal reference leads to; zero for any other reference.
int page_of(const docv1::FineRef& target) {
  return arena_index(target.ref(), kPagePrefix).value_or(0);
}

void add_link_span(docv1::TextItemBase* base, int start, int end, const PdfHyperlinkRegion& link) {
  if (start >= end) return;
  const bool linked = std::ranges::any_of(base->spans(), [&](const docv1::InlineSpan& span) {
    return span.has_range() && span.range().start() == start && span.range().end() == end &&
           (link.uri.empty() ? span.target().ref() == page_ref(link.dest_page_no)
                             : span.hyperlink() == link.uri);
  });
  if (linked) return;
  docv1::InlineSpan* span = base->add_spans();
  span->mutable_range()->set_start(start);
  span->mutable_range()->set_end(end);
  if (link.uri.empty()) {
    span->mutable_target()->set_ref(page_ref(link.dest_page_no));
  } else {
    span->set_hyperlink(link.uri);
  }
}

// Whether the middle of `box` lies in `area`, each measured against its own
// page size. A side nobody knows is taken to be the other's.
bool covers_middle(const docv1::BoundingBox& area, const docv1::Size& area_page,
                   const docv1::BoundingBox& box, const docv1::Size& box_page) {
  const auto scale = [](double from, double to) { return from > 0 && to > 0 ? to / from : 1.0; };
  const TopDownBox outer = top_down_box(area, area_page.height());
  const TopDownBox inner = top_down_box(box, box_page.height());
  const double x =
      (inner.left + inner.right) / 2 * scale(box_page.width(), area_page.width());
  const double y =
      (inner.top + inner.bottom) / 2 * scale(box_page.height(), area_page.height());
  return x >= outer.left && x <= outer.right && y >= outer.top && y <= outer.bottom;
}

void put_by_place(const PdfHyperlinkRegion& link, const docv1::Size& measured,
                  const LinkablePage& page) {
  const auto covers = [&](const docv1::ProvenanceItem& prov) {
    return prov.page_no() == link.page_no && prov.has_bbox() &&
           covers_middle(link.bbox, measured, prov.bbox(), page.size);
  };
  for (docv1::TextItemBase* base : page.texts) {
    for (const docv1::ProvenanceItem& prov : base->prov()) {
      if (!covers(prov)) continue;
      if (prov.has_charspan()) {
        add_link_span(base, prov.charspan().start(), prov.charspan().end(), link);
      } else {
        add_link_span(base, 0, static_cast<int>(utf8_codepoint_count(base->text())), link);
      }
    }
  }
  for (docv1::PictureItem* picture : page.pictures) {
    if (picture->has_hyperlink() || picture->has_target() ||
        std::ranges::none_of(picture->prov(), covers)) {
      continue;
    }
    if (link.uri.empty()) {
      picture->mutable_target()->set_ref(page_ref(link.dest_page_no));
    } else {
      picture->set_hyperlink(link.uri);
    }
  }
}

// Appends the links of one of the inspector's text items.
void append_text_links(const docv1::TextItemBase& base, std::vector<PdfHyperlinkRegion>* links) {
  if (base.prov().empty()) return;
  std::vector<char32_t> points;
  const auto add = [&](const std::string& uri, int dest_page_no, size_t start, size_t end) {
    if (points.empty()) points = chunking::decode_utf8(base.text());
    end = std::min(end, points.size());
    if (start >= end) return;
    const auto text = [&points](size_t from, size_t to) {
      return chunking::encode_utf8(points.data() + from, points.data() + to);
    };
    PdfHyperlinkRegion link;
    link.page_no = base.prov(0).page_no();
    link.words = text(start, end);
    link.before = text(start - std::min(start, kContext), start);
    link.after = text(end, std::min(end + kContext, points.size()));
    link.uri = uri;
    link.dest_page_no = dest_page_no;
    links->push_back(std::move(link));
  };
  bool in_spans = false;
  for (const docv1::InlineSpan& span : base.spans()) {
    const int page = span.has_target() ? page_of(span.target()) : 0;
    if (!span.has_range() || (!span.has_hyperlink() && page == 0)) continue;
    in_spans = true;
    add(span.hyperlink(), page, static_cast<size_t>(std::max(span.range().start(), 0)),
        static_cast<size_t>(std::max(span.range().end(), 0)));
  }
  if (!in_spans && base.has_hyperlink()) add(base.hyperlink(), 0, 0, base.text().size());
}

}  // namespace

std::vector<PdfHyperlinkRegion> inspector_links(const docv1::Document& inspector) {
  std::vector<PdfHyperlinkRegion> links;
  for (const docv1::BaseTextItem& item : inspector.texts()) {
    if (const docv1::TextItemBase* base = text_base_of(item)) append_text_links(*base, &links);
  }
  for (const docv1::PictureItem& picture : inspector.pictures()) {
    const int page = picture.has_target() ? page_of(picture.target()) : 0;
    if (!picture.has_hyperlink() && page == 0) continue;
    for (const docv1::ProvenanceItem& prov : picture.prov()) {
      if (!prov.has_bbox()) continue;
      PdfHyperlinkRegion link;
      link.page_no = prov.page_no();
      link.bbox = prov.bbox();
      link.uri = picture.hyperlink();
      link.dest_page_no = page;
      links.push_back(std::move(link));
    }
  }
  return links;
}

void put_links(const PdfCatalog& catalog, int page_no, const LinkablePage& page) {
  docv1::Size measured;
  if (const auto found = catalog.pages.find(page_no);
      found != catalog.pages.end() && found->second.size.has_value()) {
    measured = *found->second.size;
  }
  std::optional<PageWords> page_words;
  for (const PdfHyperlinkRegion& link : catalog.hyperlinks) {
    if (link.page_no != page_no || (link.uri.empty() && link.dest_page_no <= 0)) continue;
    if (link.words.empty()) {
      put_by_place(link, measured, page);
      continue;
    }
    if (!page_words.has_value()) page_words.emplace(page.texts);
    const std::optional<Words> words = page_words->find(link);
    if (!words.has_value()) continue;
    docv1::TextItemBase* base = page.texts[words->text];
    add_link_span(base, static_cast<int>(words->start), static_cast<int>(words->end), link);
    if (!link.uri.empty() && !base->has_hyperlink() && page_words->all_of_text(*words)) {
      base->set_hyperlink(link.uri);
    }
  }
}

}  // namespace grparse
