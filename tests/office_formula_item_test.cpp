// A formula object of an office document reaches the Document as LaTeX. The
// worker reads the object's StarMath command; the renderers set a formula's
// text between dollar signs, where a StarMath command does not parse.

#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse_test::require;

// Takes a Writer document with one formula object, which the office core failed
// to read when there is a problem.
void consume_formula(grparse::DoclingMapper& mapper, const std::string& command,
                     const std::string& problem) {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_id("report.docx");
  info->set_source_format("docx");
  info->set_document_type("text");
  info->set_page_count(1);
  officev1::PageRect* page = info->add_page_rects();
  page->set_width_twips(11906);
  page->set_height_twips(16838);
  mapper.consume(event);
  event.Clear();
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->set_kind(officev1::EMBEDDED_OBJECT_KIND_FORMULA);
  object->set_name("Object1");
  object->set_formula(command);
  object->mutable_position()->set_x(720);
  object->set_width_twips(1440);
  object->set_height_twips(360);
  if (!problem.empty()) object->mutable_gap()->add_problems(problem);
  mapper.consume(event);
  event.Clear();
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  event.mutable_status()->set_incomplete_items(problem.empty() ? 0 : 1);
  mapper.consume(event);
}

docv1::Document fold(const std::string& command) {
  grparse::DoclingMapper mapper;
  consume_formula(mapper, command, std::string());
  return mapper.document();
}

void verify_formula_item() {
  const std::string command = "x over {n ^ 2}";
  const docv1::Document document = fold(command);
  require(document.texts_size() == 1 && document.texts(0).has_formula(),
          "the object is one formula item");
  const docv1::TextItemBase& base = document.texts(0).formula().base();
  const std::string latex = "\\frac{x}{n^{2}}";
  require(base.text() == latex, "the text is LaTeX: " + base.text());
  require(base.orig() == command, "the command stays in orig: " + base.orig());
  require(base.prov_size() == 1 && base.prov(0).charspan().end() ==
                                       static_cast<int>(latex.size()),
          "the charspan covers the LaTeX text");
}

void verify_the_charspan_counts_characters() {
  const docv1::Document document = fold("\"où\" lambdabar");
  const docv1::TextItemBase& base = document.texts(0).formula().base();
  require(base.text() == "\\text{où}ƛ", "the text is LaTeX: " + base.text());
  require(base.prov(0).charspan().end() == 10,
          "the charspan counts characters, not bytes: " +
              std::to_string(base.prov(0).charspan().end()));
}

// A command that is only a comment says nothing, and its characters are
// escaped like those of any text.
void verify_a_comment_is_escaped() {
  const docv1::Document document = fold("%% $ x $");
  const std::string& text = document.texts(0).formula().base().text();
  require(text == "\\text{\\%\\% \\$ x \\$}", "a comment is text: " + text);
}

// A command that says nothing LaTeX can set keeps its own text, so the item
// is never blank.
void verify_formula_without_latex_keeps_the_command() {
  const docv1::Document document = fold("<?>");
  require(document.texts_size() == 1 &&
              document.texts(0).formula().base().text() == "<?>",
          "a command with no LaTeX stays as written");
}

// An equation nobody filled in is no formula that could not be read. The
// object is still listed.
void verify_an_empty_equation_is_no_item() {
  for (const std::string command : {"{ }", "", " {{} {}}\n", "\" \"", "{\" \"} \"\"", "size 12 {}", "alignc {{} {}}",
                                    "color red bold {}"}) {
    const docv1::Document document = fold(command);
    require(document.texts_size() == 0 && document.body().children_size() == 0,
            "an equation without content is no item: '" + command + "'");
    require(document.attachments_size() == 1 && document.attachments(0).item_ref().empty(),
            "the object of an empty equation is listed: '" + command + "'");
  }
}

// An equation the core failed on has no command either. It keeps its place in
// the document, and the warning says which item it is about.
void verify_an_equation_that_failed_is_an_item() {
  for (const std::string command : {"", "{ }"}) {
    grparse::DoclingMapper mapper;
    consume_formula(mapper, command, "formula-query-failed");
    const docv1::Document& document = mapper.document();
    require(document.texts_size() == 1 && document.texts(0).has_formula(),
            "an equation that failed is still an item: '" + command + "'");
    const docv1::TextItemBase& base = document.texts(0).formula().base();
    require(base.text().empty() && base.orig() == command,
            "the item has no text of its own: '" + base.text() + "'");
    require(base.prov_size() == 1 && base.prov(0).bbox().r() > base.prov(0).bbox().l(),
            "the item keeps its place");
    require(document.attachments_size() == 1 &&
                document.attachments(0).item_ref() == base.self_ref(),
            "the object names its item");
    const auto& warnings = mapper.typed_warnings();
    require(warnings.size() == 1 && warnings[0].item_ref == base.self_ref() &&
                warnings[0].message.contains("formula-query-failed"),
            "the warning is about the item");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_item_test", "ok", {
      verify_formula_item,
      verify_the_charspan_counts_characters,
      verify_a_comment_is_escaped,
      verify_formula_without_latex_keeps_the_command,
      verify_an_empty_equation_is_no_item,
      verify_an_equation_that_failed_is_an_item,
  });
}
