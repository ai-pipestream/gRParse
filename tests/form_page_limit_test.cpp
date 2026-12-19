// A page past the fold's bounds is not read (pdf_form_geometric.cpp): the
// keying abstains before it pairs the page's widgets with its words, which
// costs as much as both counts multiplied, and every widget is still folded
// as a field without a key.

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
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

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-page-limit-test", "a page past the fold's bounds is not read",
      {verify_a_page_with_too_many_widget_word_pairs_is_not_read,
       verify_a_page_with_too_many_words_is_not_read,
       verify_a_page_with_too_many_widgets_is_not_read, verify_a_page_at_the_bounds_is_read});
}
