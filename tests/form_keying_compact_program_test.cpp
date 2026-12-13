// One exclusion row per word of a key (AssignOptions::compact_program), on
// hand-built pages. The option changes the rows of the program and not the
// choices it allows: where one choice is best, every field keeps the key it
// has with the option off, from fewer rows; where several are, one of them.

#include <format>
#include <string>
#include <vector>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;

namespace fk = grparse::form_keying;

void same_choices(const Page& page, const std::vector<int>& fields, const std::string& what) {
  const fk::Assignment off = page.keyed({});
  const fk::Assignment on = page.keyed({.compact_program = true});
  require_equal(on.status, std::string("optimal"), what + ": the page is keyed");
  require(on.selected == off.selected, what + ": the same candidates are chosen");
  for (const int field : fields) {
    require_equal(key_of(on, field), key_of(off, field),
                  std::format("{}: field {} keeps its key", what, field));
  }
  require(on.program.costs.size() <= off.program.costs.size(),
          what + ": no more columns than the program row for row");
  require(on.program.rows.size() <= off.program.rows.size(), what + ": no more rows");
}

// The boxes of line 9 keyed by the line: one in each row, all in one
// column (any column is as near to the line as another).
void one_column_keyed(const fk::Assignment& assignment, const std::vector<int>& boxes,
                      const std::string& line, const std::string& what) {
  std::vector<int> keyed;
  for (size_t i = 0; i < boxes.size(); ++i) {
    if (key_of(assignment, boxes[i]) == line) keyed.push_back(static_cast<int>(i));
  }
  require_equal(keyed.size(), size_t{3}, what + ": three boxes take the line");
  for (size_t row = 0; row < keyed.size(); ++row) {
    require_equal(keyed[row] / 4, static_cast<int>(row), what + ": one in each row");
    require_equal(keyed[row] % 4, keyed.front() % 4, what + ": all in one column");
  }
}

void a_dozen_boxes_under_one_label() {
  // A numbered line's label over three rows of four date boxes, a line of
  // its own above and below.
  Page page;
  const std::string line =
      "9 Year or period requested. Enter the ending date of the tax year or period";
  page.line("8 Check this box if the transcript is to be mailed to a third party",
            {36, 300, 400, 307});
  const int mailed = page.check_box({560, 299, 568, 307});
  page.line(line, {36, 320, 420, 327});
  std::vector<int> boxes;
  for (int row = 0; row < 3; ++row) {
    for (int box = 0; box < 4; ++box) {
      const double left = 60 + 110 * box;
      const double top = 334 + 18 * row;
      boxes.push_back(page.field({left, top, left + 90, top + 14}));
    }
  }
  page.line("Signature of taxpayer", {36, 400, 160, 407});
  const int signature = page.field({170, 396, 400, 410});

  const fk::Assignment off = page.keyed({});
  const fk::Assignment on = page.keyed({.compact_program = true});
  require_equal(on.status, std::string("optimal"), "the page is keyed");
  one_column_keyed(off, boxes, line, "row for row");
  one_column_keyed(on, boxes, line, "compact");
  require_equal(key_of(on, mailed), key_of(off, mailed), "the check box keeps its key");
  require_equal(key_of(on, signature), key_of(off, signature), "the signature keeps its key");
  require(on.program.costs.size() <= off.program.costs.size(),
          "no more columns than the program row for row");
  require(on.program.rows.size() < off.program.rows.size(),
          std::format("the pairs of the line give way to one row ({} rows, {} row for row)",
                      on.program.rows.size(), off.program.rows.size()));
}

void a_check_box_and_an_amount_that_share_a_line() {
  // A row's flag and amount co-own its label: they are not kept apart.
  Page page;
  std::vector<int> fields;
  page.line("5 Other income. List type and amount", {36, 200, 260, 207});
  fields.push_back(page.check_box({300, 199, 308, 207}));
  fields.push_back(page.field({460, 196, 576, 210}));
  page.line("6 Total income. Add lines 1 through 5", {36, 220, 260, 227});
  fields.push_back(page.field({460, 216, 576, 230}));
  page.line("7 Adjustments to income", {36, 240, 200, 247});
  fields.push_back(page.field({460, 236, 576, 250}));
  same_choices(page, fields, "flag and amount");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-compact-program-test", "one exclusion row per word of a key",
      {a_dozen_boxes_under_one_label, a_check_box_and_an_amount_that_share_a_line});
}
