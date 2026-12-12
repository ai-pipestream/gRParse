// The table of recorded keys for the real forms test
// (tests/form_keying/real_forms/keys.tsv, described in the README.md beside
// it): one row per widget, tab separated, with a header line. Header only,
// and test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_FORM_KEYING_REAL_FORMS_TABLE_H
#define GRPARSE_TESTS_FORM_KEYING_REAL_FORMS_TABLE_H

#include <array>
#include <format>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace real_forms {

struct Row {
  std::string form;
  int page = 0;
  // The widget on the rendered page: left, top, right, bottom in points
  // from the top-left corner.
  std::array<double, 4> box{};
  // The widget's field name; many widgets have none, so the box names it.
  std::string widget;
  std::string verdict;
  // The key the fold gives the field; empty when it gives none.
  std::string key;
  // The reference keying's key for the same widget; empty for none.
  std::string reference;
  std::string why;
  // The hint the fold gives the field (the head along the other axis of a
  // grid of like fields); empty when it gives none.
  std::string hint;
};

inline const char* const kHeader = 
    "form\tpage\tbox\twidget\tverdict\tkey\treference\twhy\thint";

// What each verdict says of a field; `same` and `same-right` need no reason.
inline const std::set<std::string>& verdicts() {
  static const std::set<std::string> all = {
      "same",        // the key is the reference's, not read against the form
      "same-right",  // the key is the reference's and names the field
      "same-wrong",  // the key is the reference's and does not name the field
      "wording",     // the same printed label, cut or spelled another way
      "ours",        // the key names the field and the reference's does not
      "reference",   // the reference's key names the field and this one does not
      "partial",     // each names the field in part
      "neither",     // neither names the field
  };
  return all;
}

// A key for comparing: typographic quotes and dashes as ASCII, runs of
// white space as one space.
inline std::string plain(const std::string& text) {
  static const std::array<std::pair<const char*, const char*>, 6> marks = {{
      {"‘", "'"}, {"’", "'"}, {"“", "\""},
      {"”", "\""}, {"–", "-"}, {"—", "-"},
  }};
  std::string out;
  for (size_t at = 0; at < text.size();) {
    bool mapped = false;
    for (const auto& [mark, ascii] : marks) {
      if (text.compare(at, 3, mark) == 0) {
        out += ascii;
        at += 3;
        mapped = true;
        break;
      }
    }
    if (mapped) continue;
    const char c = text[at++];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (!out.empty() && out.back() != ' ') out += ' ';
    } else {
      out += c;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

inline std::vector<std::string> split(const std::string& line, char by) {
  std::vector<std::string> parts(1);
  for (const char c : line) {
    if (c == by) {
      parts.emplace_back();
    } else {
      parts.back() += c;
    }
  }
  return parts;
}

inline std::vector<Row> read_table(const std::string& path) {
  std::ifstream file(path);
  if (!file) throw std::runtime_error("cannot open " + path);
  std::vector<Row> rows;
  std::string line;
  int number = 0;
  while (std::getline(file, line)) {
    ++number;
    if (number == 1) {
      if (line != kHeader) throw std::runtime_error(path + ": the header line is not as expected");
      continue;
    }
    const std::vector<std::string> cells = split(line, '\t');
    const std::vector<std::string> sides = cells.size() == 9 ? split(cells[2], ' ')
                                                             : std::vector<std::string>();
    if (sides.size() != 4) {
      throw std::runtime_error(std::format("{}: line {} is not a row of the table", path, number));
    }
    Row& row = rows.emplace_back();
    row.form = cells[0];
    row.page = std::stoi(cells[1]);
    for (size_t side = 0; side < 4; ++side) row.box[side] = std::stod(sides[side]);
    row.widget = cells[3];
    row.verdict = cells[4];
    row.key = cells[5];
    row.reference = cells[6];
    row.why = cells[7];
    row.hint = cells[8];
  }
  return rows;
}

// A cell on one line: tabs and line ends as spaces.
inline std::string cell(std::string text) {
  for (char& c : text) {
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  }
  return text;
}

inline void write_table(const std::string& path, const std::vector<Row>& rows) {
  std::ofstream file(path);
  if (!file) throw std::runtime_error("cannot write " + path);
  file << kHeader << "\n";
  for (const Row& row : rows) {
    file << std::format("{}\t{}\t{:.1f} {:.1f} {:.1f} {:.1f}\t{}\t{}\t{}\t{}\t{}\t{}\n", row.form,
                        row.page, row.box[0], row.box[1], row.box[2], row.box[3],
                        cell(row.widget), row.verdict, cell(row.key), cell(row.reference),
                        cell(row.why), cell(row.hint));
  }
}

// What is wrong with the table itself, one line each: a verdict outside
// the list, `same`, `same-right` or `same-wrong` on keys that differ or
// another verdict on keys that do not, a verdict without its reason.
inline std::vector<std::string> check_table(const std::vector<Row>& rows) {
  std::vector<std::string> problems;
  for (const Row& row : rows) {
    const std::string where =
        std::format("keys.tsv: {} page {} {} ({})", row.form, row.page, row.widget, row.verdict);
    if (!verdicts().contains(row.verdict)) {
      problems.push_back(where + ": not a verdict; read the field against the printed form");
      continue;
    }
    const bool equal = plain(row.key) == plain(row.reference);
    const bool says_equal =
        row.verdict == "same" || row.verdict == "same-right" || row.verdict == "same-wrong";
    if (equal != says_equal) {
      problems.push_back(where + (equal ? ": the key is the reference's"
                                        : ": the key is not the reference's"));
    }
    if (row.verdict != "same" && row.verdict != "same-right" && row.why.empty()) {
      problems.push_back(where + ": a key that is not the reference's, or is wrong, needs its "
                                 "reason");
    }
  }
  return problems;
}

}  // namespace real_forms

#endif
