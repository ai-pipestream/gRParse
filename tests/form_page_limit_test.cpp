// A page past the fold's bounds is not read (form_keying_limits.h): the
// keying abstains before it pairs the page's widgets with its words, and
// every widget is still folded as a field without a key. The search for
// candidates on a page within the bounds gives up past its own limit. How
// many pages a document has is no reason not to read them.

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

// What pages that cost only what they hold stay well under; the sanitizers
// slow them many times over.
#if defined(__SANITIZE_ADDRESS__)
constexpr double kPagesSeconds = 60.0;
#else
constexpr double kPagesSeconds = 5.0;
#endif

// However many pages there are, each is read and every field has the key
// printed beside it, in the time its own page takes.
void require_every_page_read(int count, int lines) {
  FormPage page;
  const std::vector<grparse::PdfPageWidgets> pages = pages_of(count, lines, &page);
  const auto start = std::chrono::steady_clock::now();
  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric(pages, "grpc-pdfium", &page.document, 10.0);
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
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
      "form-page-limit-test", "a page past the fold's bounds is not read, whatever the document holds",
      {verify_a_page_with_too_many_widget_word_pairs_is_not_read,
       verify_a_page_with_too_many_words_is_not_read,
       verify_a_page_with_too_many_widgets_is_not_read, verify_words_only_the_document_has_count,
       verify_a_page_with_too_many_painted_segments_is_not_read,
       verify_a_long_packet_of_forms_keeps_its_keys,
       verify_many_small_pages_cost_what_they_hold,
       verify_a_page_at_the_bounds_is_read,
       verify_the_search_for_candidates_is_bounded});
}
