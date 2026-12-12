// The geometric keying on real forms, field by field.
//
// tests/form_keying/real_forms holds, for each of 13 public forms, what a
// parse had in hand when it reached the keying: the Document without its
// widgets (<form>.document.pb.gz) and the PDF backend's answers to the two
// calls the keying makes, for the widgets and for what is printed on their
// pages (<form>.forms.pbs.gz, <form>.content.pbs.gz: the messages of each
// answer, each after its length in four bytes, big end first). The test
// serves those answers from an in-process backend, fetches them the way a
// parse does, folds the widgets with FORM_FIELD_KEYING_GEOMETRIC's fold and
// compares the key of every field with keys.tsv (README.md there):
// - a key that is not the recorded one fails, whichever way it moved, so a
//   change to the keying shows every field it touches;
// - every field whose key is not the reference keying's carries a verdict
//   read from the printed form and the reason, and the test fails on a
//   difference without them;
// - a hint that is not the recorded one fails too: hints are recorded as
//   the fold gives them, without a verdict, so that a change shows.
// GRPARSE_FORM_KEYING_REAL_FORMS names the directory. With
// GRPARSE_FORM_KEYING_REAL_FORMS_WRITE set to a path, the test writes the
// table with the keys it found there instead of comparing: rows whose key
// moved lose their verdict (`unread`) unless they now equal the reference.

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/form_keying_page.h"
#include "../src/pdf_form_items.h"
#include "../src/pdf_form_page_content.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "form_keying/fixture.h"
#include "form_keying/real_forms_table.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_form_geometric.h"
#include "grparse/pdf_form_widgets.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using real_forms::Row;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// Far above the solver's ten seconds a page: the recorded keys are the
// optimum, and a loaded test machine must still reach it.
constexpr double kTimeLimitSeconds = 600.0;

std::string read_gz(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("cannot open " + path);
  const std::string bytes((std::istreambuf_iterator<char>(file)),
                          std::istreambuf_iterator<char>());
  return form_keying_fixture::gunzip(bytes, path);
}

std::vector<pdfv1::ParseResponse> messages(const std::string& path) {
  const std::string bytes = read_gz(path);
  std::vector<pdfv1::ParseResponse> all;
  size_t at = 0;
  while (at + 4 <= bytes.size()) {
    size_t size = 0;
    for (int i = 0; i < 4; ++i) size = size << 8 | static_cast<uint8_t>(bytes[at + i]);
    require(at + 4 + size <= bytes.size(), path + ": a message runs past the file");
    require(all.emplace_back().ParseFromArray(bytes.data() + at + 4, static_cast<int>(size)),
            path + ": a message does not parse");
    at += 4 + size;
  }
  require(at == bytes.size() && !all.empty(), path + ": whole messages");
  return all;
}

// Answers the widget call and the page content call with what the backend
// answered when the form was parsed.
class Recorded final : public pdfv1::PdfBackendService::Service {
 public:
  explicit Recorded(const std::string& stem)
      : forms_(messages(stem + ".forms.pbs.gz")), content_(messages(stem + ".content.pbs.gz")) {}

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest* request,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    const bool forms = request->families_size() == 1 &&
                       request->families(0) == pdfv1::PDF_FAMILY_FORM_FIELDS;
    for (const pdfv1::ParseResponse& message : forms ? forms_ : content_) writer->Write(message);
    return grpc::Status::OK;
  }

 private:
  std::vector<pdfv1::ParseResponse> forms_;
  std::vector<pdfv1::ParseResponse> content_;
};

bool close(const docv1::BoundingBox& a, const docv1::BoundingBox& b) {
  return std::abs(a.l() - b.l()) < 0.01 && std::abs(a.t() - b.t()) < 0.01 &&
         std::abs(a.r() - b.r()) < 0.01 && std::abs(a.b() - b.b()) < 0.01;
}

bool within(const docv1::BoundingBox& inner, const docv1::BoundingBox& outer) {
  const bool top_left = outer.coord_origin() == docv1::COORD_ORIGIN_TOPLEFT;
  return inner.l() > outer.l() - 0.01 && inner.r() < outer.r() + 0.01 &&
         (top_left ? inner.t() > outer.t() - 0.01 && inner.b() < outer.b() + 0.01
                   : inner.b() > outer.b() - 0.01 && inner.t() < outer.t() + 0.01);
}

// The key and the hint of the field that holds the value item at `box` on
// `page`, or, for a widget that shows no value (a push button), of the
// field named `name` whose box holds `box`; false when the document has
// neither.
bool key_at(const docv1::Document& document, int page, const docv1::BoundingBox& box,
            const std::string& name, std::string* key, std::string* hint) {
  for (const docv1::FieldItem& field : document.field_items()) {
    bool holds = field.children_size() <= 1 && field.field_name() == name &&
                 field.prov_size() > 0 && field.prov(0).page_no() == page &&
                 within(box, field.prov(0).bbox());
    std::string printed;
    std::string beside;
    for (const docv1::RefItem& child : field.children()) {
      if (!child.ref().starts_with("#/texts/")) continue;
      const docv1::TextItemBase* base =
          grparse::text_base_of(document.texts(std::stoi(child.ref().substr(8))));
      if (base == nullptr) continue;
      if (base->label() == docv1::DOC_ITEM_LABEL_FIELD_KEY) {
        printed = base->text();
      } else if (base->label() == docv1::DOC_ITEM_LABEL_FIELD_HINT) {
        beside = base->text();
      } else if (base->prov_size() > 0 &&
                 base->prov(0).page_no() == page && close(base->prov(0).bbox(), box)) {
        holds = true;
      }
    }
    if (holds) {
      *key = printed;
      *hint = beside;
      return true;
    }
  }
  return false;
}

// Every widget of `form` with the key the fold gave it, in the backend's
// order.
std::vector<Row> keyed(const std::string& directory, const std::string& form) {
  const std::string stem = directory + "/" + form;
  docv1::Document document;
  require(document.ParseFromString(read_gz(stem + ".document.pb.gz")), form + ": the document");
  Recorded backend(stem);
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&backend);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  require(server != nullptr && port != 0, form + ": the recorded backend started");
  const std::string target = "127.0.0.1:" + std::to_string(port);
  const auto deadline = std::chrono::system_clock::now() + std::chrono::seconds(60);

  grparse::PdfWidgetFetch fetch = grparse::fetch_pdf_form_widgets("recorded", target, deadline);
  require(fetch.ok && !fetch.unsupported && !fetch.pages.empty(), form + ": widgets fetched");
  std::vector<grparse::Warning> warnings;
  grparse::fetch_pdf_form_page_content("recorded", target, deadline, "", {}, fetch.engine,
                                       &fetch.pages, &warnings);
  std::vector<Row> rows;
  std::vector<docv1::BoundingBox> placed;
  for (const grparse::PdfPageWidgets& page : fetch.pages) {
    require(page.text_cells_read && page.shapes_read, form + ": the page's content was read");
    const grparse::pdf_form::PageSpace space =
        grparse::pdf_form::page_space(document, page.page_number, page.page_info);
    const auto boxes = grparse::pdf_form::field_boxes(page, space);
    for (size_t at = 0; at < page.fields.size(); ++at) {
      Row& row = rows.emplace_back();
      row.form = form;
      row.page = page.page_number;
      row.box = {boxes[at].l, boxes[at].t, boxes[at].r, boxes[at].b};
      row.widget = page.fields[at].name();
      placed.push_back(grparse::pdf_form::page_box(page.fields[at].rect(), space));
    }
  }
  for (const grparse::Warning& warning :
       grparse::fold_pdf_form_widgets_geometric(fetch.pages, fetch.engine, &document,
                                                kTimeLimitSeconds)) {
    warnings.push_back(warning);
  }
  for (const grparse::Warning& warning : warnings) {
    std::cerr << form << ": warning: " << warning.message << "\n";
  }
  require(warnings.empty(), form + ": fetched and keyed without a warning");
  for (size_t at = 0; at < rows.size(); ++at) {
    require(key_at(document, rows[at].page, placed[at], rows[at].widget, &rows[at].key,
                   &rows[at].hint),
            form + ": widget " + rows[at].widget + " on page " + std::to_string(rows[at].page) +
                " has a value in the folded document");
  }
  return rows;
}

// The recorded row of a widget: same form and page, the same box to a
// twentieth of a point.
Row* recorded_row(std::vector<Row>* table, const Row& found) {
  for (Row& row : *table) {
    if (row.form != found.form || row.page != found.page) continue;
    bool same = true;
    for (size_t side = 0; side < 4; ++side) {
      same = same && std::abs(row.box[side] - found.box[side]) < 0.06;
    }
    if (same) return &row;
  }
  return nullptr;
}

int run() {
  const char* named = std::getenv("GRPARSE_FORM_KEYING_REAL_FORMS");
  require(named != nullptr && *named != '\0', "GRPARSE_FORM_KEYING_REAL_FORMS names the fixtures");
  const std::string directory = named;
  std::vector<Row> table = real_forms::read_table(directory + "/keys.tsv");
  const char* write_to = std::getenv("GRPARSE_FORM_KEYING_REAL_FORMS_WRITE");

  std::vector<std::string> forms;
  for (const Row& row : table) {
    if (forms.empty() || forms.back() != row.form) forms.push_back(row.form);
  }
  std::vector<std::string> problems = real_forms::check_table(table);
  std::vector<bool> met(table.size(), false);
  std::vector<Row> written;
  for (const std::string& form : forms) {
    for (Row& found : keyed(directory, form)) {
      Row* row = recorded_row(&table, found);
      const std::string where = form + " page " + std::to_string(found.page) + " " + found.widget;
      if (row == nullptr) {
        problems.push_back(where + ": not in keys.tsv; its key is \"" + found.key + "\"");
        found.verdict = "unread";
      } else {
        met[static_cast<size_t>(row - table.data())] = true;
        if (row->key != found.key) {
          problems.push_back(where + ": the key is \"" + found.key + "\", keys.tsv has \"" +
                             row->key + "\" (" + row->verdict + "; the reference has \"" +
                             row->reference + "\")");
        }
        if (row->hint != found.hint) {
          problems.push_back(where + ": the hint is \"" + found.hint + "\", keys.tsv has \"" +
                             row->hint + "\"");
        }
        found.reference = row->reference;
        const bool moved = row->key != found.key;
        const bool equal = real_forms::plain(found.key) == real_forms::plain(found.reference);
        found.verdict = !moved ? row->verdict : equal ? "same" : "unread";
        found.why = !moved ? row->why : "";
      }
      written.push_back(std::move(found));
    }
  }
  for (size_t at = 0; at < table.size(); ++at) {
    if (!met[at]) {
      problems.push_back(table[at].form + " page " + std::to_string(table[at].page) + " " +
                         table[at].widget + ": in keys.tsv, not among the form's widgets");
    }
  }
  if (write_to != nullptr && *write_to != '\0') {
    real_forms::write_table(write_to, written);
    std::cout << "form-keying-real-forms-test: wrote " << written.size() << " rows to "
              << write_to << "\n";
    return 0;
  }
  if (!problems.empty()) {
    for (const std::string& problem : problems) std::cerr << problem << "\n";
    std::cerr << "form-keying-real-forms-test: " << problems.size()
              << " fields differ from tests/form_keying/real_forms/keys.tsv. Read each against "
                 "the printed form and record its key, verdict and reason there (README.md).\n";
    return 1;
  }
  std::map<std::string, int> verdicts;
  for (const Row& row : table) ++verdicts[row.verdict];
  std::cout << "form-keying-real-forms-test: " << table.size() << " fields of " << forms.size()
            << " forms keyed as recorded:";
  for (const auto& [verdict, count] : verdicts) std::cout << " " << verdict << " " << count;
  std::cout << "\n";
  return 0;
}

}  // namespace

int main() {
  try {
    return run();
  } catch (const std::exception& error) {
    std::cerr << "form-keying-real-forms-test: " << error.what() << "\n";
    return 1;
  }
}
