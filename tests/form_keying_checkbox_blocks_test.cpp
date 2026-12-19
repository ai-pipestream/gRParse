// The checkbox of a checkbox block (form_keying_checkbox_blocks.h): which
// widget a checkbox label's region takes in, and that the page reader hands
// the keying regions that hold their checkbox.

#include <format>
#include <string>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying_checkbox_blocks.h"
#include "form_keying_page.h"
#include "support/check.h"
#include "support/form_page.h"

namespace {

using grparse::pdf_form::take_in_checkboxes;
using grparse_test::FormPage;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace fk = grparse::form_keying;

std::string shown(const fk::Box& box) {
  return std::format("{} {} {} {}", box.l, box.t, box.r, box.b);
}

// A region of one line per box, closed around its lines.
fk::Region block(int id, const std::vector<fk::Box>& lines,
                 fk::Label label = fk::Label::kCheckboxUnselected) {
  fk::Region region;
  region.id = id;
  region.label = label;
  for (const fk::Box& line : lines) region.cells.push_back({id * 10, "label", line});
  region.box = fk::enclosing(lines);
  return region;
}

fk::Widget checkbox(const fk::Box& box) {
  fk::Widget widget;
  widget.box = box;
  widget.button = true;
  return widget;
}

void verify_a_label_takes_in_the_checkbox_beside_it() {
  // A box before its label, a box after its label, each 4 points away.
  std::vector<fk::Region> regions = {block(0, {{100, 100, 160, 107}}),
                                     block(1, {{300, 100, 360, 107}})};
  const std::vector<fk::Widget> widgets = {checkbox({88, 98, 96, 106}),
                                           checkbox({364, 99, 372, 107})};
  take_in_checkboxes(widgets, &regions);
  require_equal(shown(regions[0].box), "88 98 160 107", "the box before the label is in its block");
  require_equal(shown(regions[1].box), "300 99 372 107", "the box after the label is in its block");
  for (size_t at = 0; at < regions.size(); ++at) {
    require(fk::intersection_over_self(widgets[at].box, regions[at].box) >= fk::kWidgetCoverage,
            "the keying finds the checkbox inside the block");
  }
}

void verify_each_label_of_a_row_takes_its_own_checkbox() {
  // [ ] Yes [ ] No: the second box is 6 from "Yes" and 4 from "No".
  std::vector<fk::Region> regions = {block(0, {{112, 100, 130, 107}}),
                                     block(1, {{148, 100, 162, 107}})};
  const std::vector<fk::Widget> widgets = {checkbox({100, 99, 108, 107}),
                                           checkbox({136, 99, 144, 107})};
  take_in_checkboxes(widgets, &regions);
  require_equal(shown(regions[0].box), "100 99 130 107", "Yes takes the box before it");
  require_equal(shown(regions[1].box), "136 99 162 107", "No takes the box before it");

  // One box between two labels joins the closer label only.
  std::vector<fk::Region> two = {block(0, {{100, 100, 130, 107}}),
                                 block(1, {{150, 100, 180, 107}})};
  take_in_checkboxes(std::vector<fk::Widget>{checkbox({134, 99, 142, 107})}, &two);
  require_equal(shown(two[0].box), "100 99 142 107", "the closer label takes the box");
  require_equal(shown(two[1].box), "150 100 180 107", "the other label keeps its box");
}

void verify_a_checkbox_on_a_later_line_of_the_label_counts() {
  // The box ends the second line of a two-line label.
  std::vector<fk::Region> regions = {block(0, {{100, 100, 300, 107}, {100, 110, 180, 117}})};
  take_in_checkboxes(std::vector<fk::Widget>{checkbox({184, 109, 192, 117})}, &regions);
  require_equal(shown(regions[0].box), "100 100 300 117", "the box is within the block's width");
  // A box that starts inside a line's width and is taller than the line.
  std::vector<fk::Region> over = {block(0, {{100, 100, 300, 107}})};
  take_in_checkboxes(std::vector<fk::Widget>{checkbox({200, 97, 210, 109})}, &over);
  require_equal(shown(over[0].box), "100 97 300 109", "a box on the line itself raises the block");
}

void verify_what_is_no_checkbox_of_the_label_stays_outside() {
  const fk::Box label = {100, 100, 160, 107};
  auto after = [&](const fk::Widget& widget, fk::Label kind = fk::Label::kCheckboxUnselected) {
    std::vector<fk::Region> regions = {block(0, {label}, kind)};
    take_in_checkboxes(std::vector<fk::Widget>{widget}, &regions);
    return shown(regions[0].box);
  };
  const std::string untouched = shown(label);
  // Three line heights is the reach: 21 points from the label's end.
  require_equal(after(checkbox({181, 99, 189, 107})), "100 99 189 107", "a box 21 away is taken");
  require_equal(after(checkbox({181.5, 99, 189.5, 107})), untouched, "a box further away is not");
  require_equal(after(checkbox({88, 108, 96, 116})), untouched, "nor a box on the line below");
  require_equal(after(checkbox({88, 104, 96, 112})), untouched,
                "nor a box that shares less than half the line");
  fk::Widget text_field = checkbox({164, 99, 260, 107});
  text_field.button = false;
  require_equal(after(text_field), untouched, "nor a text field");
  fk::Widget push = checkbox({164, 99, 172, 107});
  push.flags = fk::kPushButtonFlag;
  require_equal(after(push), untouched, "nor a push button");
  require_equal(after(checkbox({88, 99, 96, 107}), fk::Label::kOther), untouched,
                "and a paragraph takes no checkbox");
  // A checkbox item with no printed line has nothing to stand beside.
  std::vector<fk::Region> empty = {block(0, {label})};
  empty[0].cells.clear();
  take_in_checkboxes(std::vector<fk::Widget>{checkbox({88, 99, 96, 107})}, &empty);
  require_equal(shown(empty[0].box), untouched, "a block without lines is left alone");
}

void verify_the_page_reader_hands_over_blocks_that_hold_their_checkbox() {
  FormPage page;
  page.text("Telephone No.", {100, 100, 152, 107}, docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
  page.text("Fax No.", {200, 100, 228, 107}, docv1::DOC_ITEM_LABEL_TEXT);
  page.field(pdfv1::FORM_FIELD_KIND_CHECK_BOX, "new_phone", {156, 98, 164, 106});
  page.field(pdfv1::FORM_FIELD_KIND_CHECK_BOX, "new_fax", {232, 98, 240, 106});

  const auto read = grparse::pdf_form::read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);
  require_equal(read.regions.size(), size_t{2}, "two blocks are read");
  require_equal(shown(read.regions[0].box), "100 98 164 107",
                "the checkbox item's block holds its checkbox");
  require_equal(shown(read.regions[1].box), "200 100 228 107",
                "a paragraph beside a checkbox stays as wide as its text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-checkbox-blocks-test", "checkbox blocks hold their checkbox",
      {verify_a_label_takes_in_the_checkbox_beside_it,
       verify_each_label_of_a_row_takes_its_own_checkbox,
       verify_a_checkbox_on_a_later_line_of_the_label_counts,
       verify_what_is_no_checkbox_of_the_label_stays_outside,
       verify_the_page_reader_hands_over_blocks_that_hold_their_checkbox});
}
