// A page past the fold's bounds is not read (form_keying_limits.h): the
// keying abstains before it pairs the page's widgets with its words, and
// every widget is still folded as a field without a key. The bounds are
// settings, by default far past any page a form has; pages within them are
// read through indexes and cost what they hold. The search for candidates
// on a page gives up past its own limit. How many pages a document has is
// no reason not to read them.

#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "form_keying_limits.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::TopLeft;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

size_t count(const std::string& text, const std::string& part) {
  size_t found = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++found;
  return found;
}

// `widgets` text fields and `words` words, each word its own body text and
// text cell (with `items`) or a text cell alone.
FormPage page_of(int widgets, int words, bool items) {
  FormPage page;
  for (int i = 0; i < words; ++i) {
    const double l = 10 + (i % 50) * 11.5;
    const double t = 10 + (i / 50 % 80) * 9.5;
    const std::string word = "w" + std::to_string(i);
    if (items) {
      page.text(word, {l, t, l + 10, t + 8});
    } else {
      page.cell(word, {l, t, l + 10, t + 8});
    }
  }
  for (int i = 0; i < widgets; ++i) {
    const double l = 10 + (i % 50) * 11.5;
    const double t = 10 + (i / 50 % 80) * 9.5;
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f" + std::to_string(i), {l, t + 1, l + 10, t + 8});
  }
  return page;
}

constexpr const char* kWidgetsSetting = "GRPARSE_FORM_KEYING_MAX_PAGE_WIDGETS";
constexpr const char* kWordsSetting = "GRPARSE_FORM_KEYING_MAX_PAGE_WORDS";
constexpr const char* kPairsSetting = "GRPARSE_FORM_KEYING_MAX_PAGE_PAIRS";
constexpr const char* kSegmentsSetting = "GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS";

// The page limits set to these for the life of the object, then unset.
class Limits {
 public:
  Limits(const char* widgets, const char* words, const char* pairs, const char* segments) {
    set(kWidgetsSetting, widgets);
    set(kWordsSetting, words);
    set(kPairsSetting, pairs);
    set(kSegmentsSetting, segments);
  }
  Limits(const Limits&) = delete;
  Limits& operator=(const Limits&) = delete;
  ~Limits() {
    for (const char* name : {kWidgetsSetting, kWordsSetting, kPairsSetting, kSegmentsSetting}) {
      ::unsetenv(name);
    }
  }

 private:
  static void set(const char* name, const char* value) {
    if (value != nullptr) ::setenv(name, value, 1);
  }
};

// The processor time the test has used so far. The clock on the wall also
// counts the waits for a processor: pages that take 0.4 s of work took 5.4 s
// on a build machine four times oversubscribed.
double processor_seconds() {
  return static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC);
}

// What pages that cost only what they hold are well under. There is no time
// limit under the sanitizer: sanitize.yml has it record a full stack for each
// allocation, which slows these pages more than a hundred times, and by how
// much depends on the runner. The image builds check the time.
#if defined(__SANITIZE_ADDRESS__)
constexpr double kPagesSeconds = std::numeric_limits<double>::infinity();
#else
constexpr double kPagesSeconds = 5.0;
#endif

// One warning naming the counts, every widget a field with no key, and
// every word left in the body; the page's words are not read.
void require_unread(FormPage* page, int widgets, int words, bool items) {
  const double start = processor_seconds();
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page->widgets}, "grpc-pdfium", &page->document, 10.0);
  const double seconds = processor_seconds() - start;
  require_equal(warnings.size(), size_t{1}, "one warning");
  require_equal(warnings[0].message,
                "form field keying, page 1: the keying abstained (skipped: " +
                    std::to_string(widgets) + " widgets x " + std::to_string(words) +
                    " words exceed the page limit); values are kept without keys",
                "naming both counts");
  require_equal(page->document.field_items_size(), widgets, "every widget is a field");
  const std::string tree = outline(page->document);
  require_equal(count(tree, "field_key"), size_t{0}, "none has a key");
  if (items) {
    require_equal(count(tree, "text \"w"), static_cast<size_t>(words),
                  "every word stays in the body");
  }
  require(seconds < 5.0, "the page is not read: " + std::to_string(seconds) + " s");
}

void verify_a_page_with_too_many_widget_word_pairs_is_not_read() {
  const Limits limits(nullptr, nullptr, "60000", nullptr);
  FormPage page = page_of(60, 1001, true);
  require_unread(&page, 60, 1001, true);
}

void verify_a_page_with_too_many_words_is_not_read() {
  const Limits limits(nullptr, "1000", nullptr, nullptr);
  FormPage page = page_of(1, 1001, false);
  require_unread(&page, 1, 1001, false);
}

void verify_a_page_with_too_many_widgets_is_not_read() {
  const Limits limits("100", nullptr, nullptr, nullptr);
  FormPage page = page_of(101, 1, true);
  require_unread(&page, 101, 1, true);
}

void verify_words_only_the_document_has_count() {
  // The backend sent no words: the fold reads the document's own, and
  // counts them.
  const Limits limits(nullptr, "1000", nullptr, nullptr);
  FormPage page;
  for (int i = 0; i < 1001; ++i) {
    const double l = 10 + (i % 50) * 11.5;
    const double t = 10 + (i / 50 % 80) * 9.5;
    page.text("w" + std::to_string(i), {l, t, l + 10, t + 8}, docv1::DOC_ITEM_LABEL_TEXT, false);
  }
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f0", {10, 11, 20, 18});
  page.widgets.text_cells_read = false;
  require_unread(&page, 1, 1001, true);
}

// `count` painted segments in one stroked path, far under the fields:
// pieces of rule on two lines half a point apart, the second line's after
// the first's, none reaching the next (the shape that made joining rules
// compare every piece of a line with every piece before it).
void paint(FormPage* page, int count) {
  pdfv1::VectorShape& shape = page->widgets.shapes.emplace_back();
  shape.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
  const int half = count / 4;
  for (int i = 0; i < count; i += 2) {
    const int piece = i / 2;
    const bool first = piece < half;
    const double x = first ? 10.0 * piece : 10.0 * piece + 100.0;
    const double y = first ? 700.0 : 700.5;
    pdfv1::PathPoint* from = shape.add_segments()->mutable_move_to();
    from->set_x(x);
    from->set_y(y);
    pdfv1::PathPoint* to = shape.add_segments()->mutable_line_to();
    to->set_x(x + 6.0);
    to->set_y(y);
  }
}

void verify_a_page_with_too_many_painted_segments_is_not_read() {
  const Limits limits(nullptr, nullptr, nullptr, "1000");
  FormPage page = page_of(1, 1, true);
  paint(&page, 1002);
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  require_equal(warnings.size(), size_t{1}, "one warning");
  require_equal(warnings[0].message,
                std::string("form field keying, page 1: the keying abstained (skipped: 1002 "
                            "painted segments exceed the page limit); values are kept without "
                            "keys"),
                "naming the segments");
  require_equal(page.document.field_items_size(), 1, "the widget is a field");
}

void verify_the_limits_by_default() {
  const grparse::pdf_form::PageLimits limits = grparse::pdf_form::page_limits();
  require_equal(limits.widgets, size_t{10'000}, "widgets");
  require_equal(limits.words, size_t{100'000}, "words");
  require_equal(limits.pairs, size_t{100'000'000}, "widget and word pairs");
  require_equal(limits.segments, size_t{2'000'000}, "painted segments");
  const Limits set("7", "8", "9", "10");
  const grparse::pdf_form::PageLimits read = grparse::pdf_form::page_limits();
  require(read.widgets == 7 && read.words == 8 && read.pairs == 9 && read.segments == 10,
          "each as set");
}

void verify_a_malformed_limit_is_refused() {
  for (const char* value : {"0", "-5", "", "12x", "x", " 5", "99999999999999999999999"}) {
    const Limits limits(nullptr, nullptr, nullptr, value);
    bool refused = false;
    try {
      grparse::pdf_form::page_limits();
    } catch (const std::invalid_argument& error) {
      refused = std::string(error.what()) ==
                "GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS must be a positive integer";
    }
    require(refused, std::string("refused: \"") + value + "\"");
  }
}

void verify_a_limit_past_its_index_is_refused() {
  const auto check = [](const char* name, size_t bound,
                        auto make_limits, auto field_of) {
    const std::string accepted = std::to_string(bound);
    {
      const Limits limits = make_limits(accepted.c_str());
      const grparse::pdf_form::PageLimits read = grparse::pdf_form::page_limits();
      require_equal(field_of(read), bound, std::string("accepted max: ") + name);
    }
    const std::string too_large = std::to_string(bound + 1);
    {
      const Limits limits = make_limits(too_large.c_str());
      bool refused = false;
      try {
        grparse::pdf_form::page_limits();
      } catch (const std::invalid_argument& error) {
        refused = std::string(error.what()) ==
                  std::string(name) + " must be at most " + std::to_string(bound);
      }
      require(refused, std::string("refused above max: ") + name);
    }
  };
  check(
      kWidgetsSetting, grparse::pdf_form::kMaxPageWidgetsLimit,
      [](const char* v) { return Limits(v, nullptr, nullptr, nullptr); },
      [](const grparse::pdf_form::PageLimits& l) { return l.widgets; });
  check(
      kWordsSetting, grparse::pdf_form::kMaxPageWordsLimit,
      [](const char* v) { return Limits(nullptr, v, nullptr, nullptr); },
      [](const grparse::pdf_form::PageLimits& l) { return l.words; });
  check(
      kSegmentsSetting, grparse::pdf_form::kMaxPageSegmentsLimit,
      [](const char* v) { return Limits(nullptr, nullptr, nullptr, v); },
      [](const grparse::pdf_form::PageLimits& l) { return l.segments; });
}

// A page of a real form drew 39,546 segments, 2.5 times the first bound on
// them: within the bounds now, read, and keyed, in the time a page takes.
void verify_a_drawn_page_is_read() {
  FormPage page;
  page.text("Name", {72, 20, 120, 30});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f0", {140, 20, 300, 30});
  paint(&page, 40'000);
  const double start = processor_seconds();
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  const double seconds = processor_seconds() - start;
  require(warnings.empty(), "read, got: " +
                                (warnings.empty() ? std::string() : warnings[0].message));
  const std::string tree = outline(page.document);
  require_equal(count(tree, "field_key"), size_t{1}, "the field has its key");
  require(seconds < kPagesSeconds, "the page takes " + std::to_string(seconds) + " s");
}

// `count` pages, each with `lines` labels one below the other and a field
// beside each.
std::vector<grparse::PdfPageWidgets> pages_of(int count, int lines, FormPage* page) {
  std::vector<grparse::PdfPageWidgets> pages;
  for (int number = 1; number <= count; ++number) {
    page->widgets.page_number = number;
    if (number > 1) {
      grparse_test::add_page(&page->document, number, FormPage::kWidth, FormPage::kHeight);
    }
    for (int line = 0; line < lines; ++line) {
      const double t = 20.0 + 14.0 * line;
      page->text("Name" + std::to_string(line), {72, t, 120, t + 10});
      page->field(pdfv1::FORM_FIELD_KIND_TEXT, "f" + std::to_string(line), {140, t, 300, t + 10});
    }
    pages.push_back(page->widgets);
    page->widgets.fields.clear();
    page->widgets.text_cells.clear();
  }
  return pages;
}

// However many pages there are, each is read and every field has the key
// printed beside it, in the time its own page takes.
void require_every_page_read(int count, int lines) {
  FormPage page;
  const std::vector<grparse::PdfPageWidgets> pages = pages_of(count, lines, &page);
  const double start = processor_seconds();
  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric(pages, "grpc-pdfium", &page.document, 10.0);
  const double seconds = processor_seconds() - start;
  require(warnings.empty(), "every page is read, got: " +
                                (warnings.empty() ? std::string() : warnings[0].message));
  require_equal(page.document.field_items_size(), count * lines, "every widget is a field");
  for (const docv1::FieldItem& field : page.document.field_items()) {
    require(!field.children().empty() && field.children(0).ref().starts_with("#/texts/"),
            "the field has a key");
    const docv1::TextItemBase* key = grparse::text_base_of(
        page.document.texts(std::stoi(field.children(0).ref().substr(8))));
    require(key != nullptr && key->label() == docv1::DOC_ITEM_LABEL_FIELD_KEY,
            "its first child is the key");
    require_equal(key->text(), "Name" + field.field_name().substr(1), "the label beside it");
    require_equal(key->prov(0).page_no(), field.prov(0).page_no(), "on its own page");
  }
  require(seconds < kPagesSeconds, "the pages take " + std::to_string(seconds) + " s");
}

// A long packet of ordinary forms.
void verify_a_long_packet_of_forms_keeps_its_keys() { require_every_page_read(150, 40); }

// Looking through the whole document for each page took 7 s and more for
// these.
void verify_many_small_pages_cost_what_they_hold() { require_every_page_read(4000, 1); }

void verify_a_large_page_is_read() {
  // 2,000 widgets and 20,000 words, twice and nearly twice the first bounds
  // and twenty times the widget and word pairs: read, in the time a page
  // takes, and the keying's own limit on values and texts abstains, as the
  // reference's does.
  FormPage page = page_of(2000, 20000, true);
  const double start = processor_seconds();
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  const double seconds = processor_seconds() - start;
  require_equal(warnings.size(), size_t{1}, "one warning");
  require(warnings[0].message.contains("values x") &&
              warnings[0].message.contains("key texts exceed the page limit"),
          "the keying's own limit: " + warnings[0].message);
  require_equal(page.document.field_items_size(), 2000, "every widget is a field");
  require(seconds < kPagesSeconds, "the page takes " + std::to_string(seconds) + " s");
}

// A page full of words with a field after each, 100 to a line.
FormPage crowded(int fields, int words) {
  FormPage page;
  const auto at = [](int index, double right) {
    const double x = 10.0 + (index % 100) * 20.0 + right;
    const double y = 10.0 + (index / 100) * 12.0;
    return TopLeft{x, y, x + 8.0, y + 10.0};
  };
  for (int i = 0; i < words; ++i) page.text("word" + std::to_string(i), at(i, 0.0));
  for (int i = 0; i < fields; ++i) {
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f" + std::to_string(i), at(i, 10.0),
               "v" + std::to_string(i));
  }
  return page;
}

// Every field of the page as it came, in order, none with a key.
void require_unkeyed(const FormPage& page, int texts) {
  require_equal(static_cast<size_t>(page.document.field_items_size()), page.widgets.fields.size(),
                "a field item per widget");
  for (int i = 0; i < page.document.field_items_size(); ++i) {
    const docv1::FieldItem& field = page.document.field_items(i);
    const std::string name = std::to_string(i);
    require_equal(field.field_name(), "f" + name, "field " + name + " keeps its name");
    require_equal(field.value(), "v" + name, "field " + name + " keeps its value");
  }
  int printed = 0;
  for (const docv1::BaseTextItem& text : page.document.texts()) {
    require(grparse::text_base_of(text) == nullptr ||
                grparse::text_base_of(text)->label() != docv1::DOC_ITEM_LABEL_FIELD_KEY,
            "no field has a key");
    if (!text.has_field_value()) ++printed;
  }
  require_equal(printed, texts, "the printed text stays");
}

// 300 fields side by side under 300 words are within the limits on the
// page's size, and made half a million candidates over minutes before the
// limit on their number was asked.
void verify_the_search_for_candidates_is_bounded() {
  FormPage page = crowded(300, 300);
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  require_equal(warnings.size(), size_t{1}, "the abstention is reported once");
  require_equal(warnings[0].message,
                "form field keying, page 1: the keying abstained (skipped: 300 values x 300 key "
                "texts exceed the search limit); values outside tables are kept without keys",
                "the search gives up and says so");
  require_unkeyed(page, 300);
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-page-limit-test", "a page past the fold's bounds is not read, whatever the document holds",
      {verify_a_page_with_too_many_widget_word_pairs_is_not_read,
       verify_a_page_with_too_many_words_is_not_read,
       verify_a_page_with_too_many_widgets_is_not_read, verify_words_only_the_document_has_count,
       verify_a_page_with_too_many_painted_segments_is_not_read, verify_the_limits_by_default,
       verify_a_malformed_limit_is_refused, verify_a_limit_past_its_index_is_refused,
       verify_a_drawn_page_is_read,
       verify_a_long_packet_of_forms_keeps_its_keys,
       verify_many_small_pages_cost_what_they_hold, verify_a_large_page_is_read,
       verify_the_search_for_candidates_is_bounded});
}
