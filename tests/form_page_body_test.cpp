// Where a page's fields enter the body when the body is not in page order
// (form_page_body.cpp): every page is folded in a body of its own blocks,
// and its fields must stand in the whole body where they would had it been
// folded there.

#include <string>
#include <utility>
#include <vector>

#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require_equal;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr grparse_test::TopLeft kLabel{72, 100, 150, 112};
constexpr grparse_test::TopLeft kField{160, 97, 400, 115};
constexpr grparse_test::TopLeft kHeading{72, 40, 300, 56};

// Adds blocks and fields page by page in any order, then folds them all.
class Pages {
 public:
  explicit Pages(int count) : widgets_(static_cast<size_t>(count), all_.widgets) {
    for (int number = 1; number <= count; ++number) {
      widgets_[static_cast<size_t>(number - 1)].page_number = number;
      if (number > 1) {
        grparse_test::add_page(&all_.document, number, FormPage::kWidth, FormPage::kHeight);
      }
    }
  }

  // A block above the field and its label, which stays.
  void block(int page, const std::string& text) {
    on(page, [&] { all_.text(text, kHeading); });
  }
  // The field's label, which leaves the body as the field's key.
  void label(int page, const std::string& text) {
    on(page, [&] { all_.text(text, kLabel); });
  }
  // The words a field shows, read from the page as a block: it leaves the
  // body, the field says them.
  void shown_value(int page, const std::string& value) {
    on(page, [&] { all_.text(value, {165, 100, 200, 112}); });
  }
  void field(int page, const std::string& name, const std::string& value) {
    on(page, [&] { all_.field(pdfv1::FORM_FIELD_KIND_TEXT, name, kField, value); });
  }

  // Another part of the page, after all the parts there are.
  void repeat(int page) {
    widgets_.push_back(FormPage().widgets);
    widgets_.back().page_number = page;
  }

  std::string folded() {
    require_equal(
        grparse::fold_pdf_form_widgets_geometric(widgets_, "grpc-pdfium", &all_.document, 10.0)
            .size(),
        size_t{0}, "every page is read");
    return outline(all_.document);
  }

 private:
  template <typename Add>
  void on(int part, const Add& add) {
    grparse::PdfPageWidgets& widgets = widgets_[static_cast<size_t>(part - 1)];
    std::swap(all_.widgets, widgets);
    add();
    std::swap(all_.widgets, widgets);
  }

  FormPage all_;
  std::vector<grparse::PdfPageWidgets> widgets_;
};

std::string region(const std::string& name, const std::string& value) {
  return "field_region\n  field name=" + name + " kind=text value=\"" + value +
         "\"\n    field_value \"" + value + "\"\n";
}

// The field reads after the page's last block, and stays next to it: not
// before the block that leaves, which another page's block parts from it.
void verify_fields_follow_the_last_block_that_stays() {
  Pages pages(2);
  pages.block(1, "First page.");
  pages.block(2, "Second page.");
  pages.label(1, "Total");
  pages.field(1, "total", "42");
  require_equal(pages.folded(),
                "text \"First page.\"\n"
                "field_region\n"
                "  field name=total kind=text value=\"42\"\n"
                "    field_key \"Total\"\n"
                "    field_value \"42\"\n"
                "text \"Second page.\"\n",
                "after the first page's block");
}

// No block of the second page stays, so its field goes after the last block
// of an earlier page, though its own block stood before that.
void verify_fields_without_a_block_follow_the_earlier_pages() {
  Pages pages(3);
  pages.shown_value(2, "42");
  pages.block(1, "First page.");
  pages.block(3, "Third page.");
  pages.field(2, "total", "42");
  require_equal(pages.folded(),
                "text \"First page.\"\n" + region("total", "42") + "text \"Third page.\"\n",
                "after the first page");
}

// The same on a page that never had a block.
void verify_fields_of_an_empty_page_stand_between_its_neighbours() {
  Pages pages(3);
  pages.block(1, "First page.");
  pages.block(3, "Third page.");
  pages.field(2, "total", "42");
  require_equal(pages.folded(),
                "text \"First page.\"\n" + region("total", "42") + "text \"Third page.\"\n",
                "between the pages");
}

// The backend sent one page in two parts: the fields of both are kept.
void verify_a_page_in_two_parts_keeps_the_fields_of_both() {
  Pages pages(3);
  pages.block(1, "First page.");
  pages.block(3, "Third page.");
  pages.field(2, "total", "42");
  pages.repeat(2);
  pages.field(4, "tax", "7");
  require_equal(pages.folded(),
                "text \"First page.\"\n" + region("total", "42") + region("tax", "7") +
                    "text \"Third page.\"\n",
                "both between the pages");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-page-body-test", "a page's fields stand where they would in the whole body",
      {verify_fields_follow_the_last_block_that_stays,
       verify_fields_without_a_block_follow_the_earlier_pages,
       verify_fields_of_an_empty_page_stand_between_its_neighbours,
       verify_a_page_in_two_parts_keeps_the_fields_of_both});
}
