// A page or a document past the fold's bounds is not read
// (form_keying_limits.h): the keying abstains before it pairs the page's
// widgets with its words or looks through the document for each page, and
// every widget is still folded as a field without a key. And the search for
// candidates on a page within the bounds gives up past its own limit.

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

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

// One warning naming the counts, every widget a field with no key, and
// every word left in the body; the page's words are not read.
void require_unread(FormPage* page, int widgets, int words, bool items) {
  const auto start = std::chrono::steady_clock::now();
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page->widgets}, "grpc-pdfium", &page->document, 10.0);
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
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
  FormPage page = page_of(1000, 2001, true);
  require_unread(&page, 1000, 2001, true);
}

void verify_a_page_with_too_many_words_is_not_read() {
  FormPage page = page_of(1, 12001, false);
  require_unread(&page, 1, 12001, false);
}

void verify_a_page_with_too_many_widgets_is_not_read() {
  FormPage page = page_of(1001, 1, true);
  require_unread(&page, 1001, 1, true);
}

void verify_words_only_the_document_has_count() {
  // The backend sent no words: the fold reads the document's own, and
  // counts them.
  FormPage page;
  for (int i = 0; i < 12001; ++i) {
    const double l = 10 + (i % 50) * 11.5;
    const double t = 10 + (i / 50 % 80) * 9.5;
    page.text("w" + std::to_string(i), {l, t, l + 10, t + 8}, docv1::DOC_ITEM_LABEL_TEXT, false);
  }
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f0", {10, 11, 20, 18});
  page.widgets.text_cells_read = false;
  require_unread(&page, 1, 12001, true);
}

void verify_a_page_with_too_many_painted_segments_is_not_read() {
  FormPage page = page_of(1, 1, true);
  pdfv1::VectorShape& shape = page.widgets.shapes.emplace_back();
  shape.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
  for (int i = 0; i <= 16000; ++i) {
    pdfv1::PathPoint* point = i == 0 ? shape.add_segments()->mutable_move_to()
                                     : shape.add_segments()->mutable_line_to();
    point->set_x(10 + i % 2 * 0.5 + i * 0.01);
    point->set_y(500);
  }
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  require_equal(warnings.size(), size_t{1}, "one warning");
  require_equal(warnings[0].message,
                std::string("form field keying, page 1: the keying abstained (skipped: 16001 "
                            "painted segments exceed the page limit); values are kept without "
                            "keys"),
                "naming the segments");
  require_equal(page.document.field_items_size(), 1, "the widget is a field");
}

// `count` pages, each with one label and one field beside it.
std::vector<grparse::PdfPageWidgets> pages_of(int count, FormPage* page) {
  std::vector<grparse::PdfPageWidgets> pages;
  for (int number = 1; number <= count; ++number) {
    if (number > 1) {
      page->widgets.page_number = number;
      grparse_test::add_page(&page->document, number, FormPage::kWidth, FormPage::kHeight);
    }
    page->text("Name", {72, 100, 110, 112});
    page->field(pdfv1::FORM_FIELD_KIND_TEXT, "f" + std::to_string(number), {160, 97, 400, 115});
    pages.push_back(page->widgets);
    page->widgets.fields.clear();
    page->widgets.text_cells.clear();
  }
  return pages;
}

void verify_a_document_with_too_many_pages_for_its_size_is_not_read() {
  // Each page read looks through the whole document: 900 pages of 2,700
  // items are past the document's bound, though every page is small.
  FormPage page;
  const std::vector<grparse::PdfPageWidgets> pages = pages_of(900, &page);
  const auto start = std::chrono::steady_clock::now();
  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric(pages, "grpc-pdfium", &page.document, 10.0);
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  require_equal(warnings.size(), size_t{900}, "one warning per page");
  require_equal(warnings[899].message,
                std::string("form field keying, page 900: the keying abstained (skipped: 900 "
                            "pages with widgets x 2700 document items exceed the document "
                            "limit); values are kept without keys"),
                "naming the pages and the items");
  require_equal(page.document.field_items_size(), 900, "every widget is a field");
  require_equal(count(outline(page.document), "field_key"), size_t{0}, "none has a key");
  const auto& children = page.document.body().children();
  require_equal(children.size(), 1800, "a text and a field region per page");
  require(children.Get(0).ref() == "#/texts/0" && children.Get(1).ref() == "#/field_regions/0" &&
              children.Get(1798).ref() == "#/texts/899" &&
              children.Get(1799).ref() == "#/field_regions/899",
          "each page's region after the page's text");
  require(seconds < 5.0, "in one pass: " + std::to_string(seconds) + " s");
}

void verify_a_document_under_its_bound_is_read() {
  FormPage page;
  const std::vector<grparse::PdfPageWidgets> pages = pages_of(800, &page);
  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric(pages, "grpc-pdfium", &page.document, 10.0);
  require(warnings.empty(), "800 pages of 2,400 items are read");
  require_equal(count(outline(page.document), "field_key \"Name\""), size_t{800},
                "every field keyed by its label");
}

void verify_a_page_at_the_bounds_is_read() {
  // 1,000 widgets and 2,000 words: read, and the keying's own limit on
  // values and texts abstains.
  FormPage page = page_of(1000, 2000, true);
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);
  require_equal(warnings.size(), size_t{1}, "one warning");
  require(warnings[0].message.contains("values x") &&
              warnings[0].message.contains("key texts exceed the page limit"),
          "the keying's own limit: " + warnings[0].message);
  require_equal(page.document.field_items_size(), 1000, "every widget is a field");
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
      "form-page-limit-test", "a page or document past the fold's bounds is not read",
      {verify_a_page_with_too_many_widget_word_pairs_is_not_read,
       verify_a_page_with_too_many_words_is_not_read,
       verify_a_page_with_too_many_widgets_is_not_read, verify_words_only_the_document_has_count,
       verify_a_page_with_too_many_painted_segments_is_not_read,
       verify_a_document_with_too_many_pages_for_its_size_is_not_read,
       verify_a_document_under_its_bound_is_read, verify_a_page_at_the_bounds_is_read,
       verify_the_search_for_candidates_is_bounded});
}
