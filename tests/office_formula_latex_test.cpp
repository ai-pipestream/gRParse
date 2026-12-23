// A formula object of an office document reaches the Document as LaTeX. The
// worker reads the object's StarMath command; the renderers set a formula's
// text between dollar signs, where a StarMath command does not parse.

#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "grparse/office_fold/starmath_latex.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse::office_fold::starmath_to_latex;
using grparse_test::require;

void starmath(std::string_view command, const std::string& expected) {
  const std::string latex = starmath_to_latex(command);
  require(latex == expected, "'" + std::string(command) + "' gave '" + latex +
                                 "', expected '" + expected + "'");
}

void verify_starmath() {
  starmath("a = b", "a=b");
  starmath("A\"=\"π {r} ^ {2} \" \"", "A= \\pi r^{2}");
  starmath("%alpha + %iBETA", "\\alpha +Β");
  starmath("a over b", "\\frac{a}{b}");
  starmath("a cdot b over c", "\\frac{a \\cdot b}{c}");
  starmath("a + b over c", "a+\\frac{b}{c}");
  starmath("x = {- b ± sqrt {{b} ^ {2} \"-\"4 ac}} over {2 a}",
           "x=\\frac{-b \\pm \\sqrt{b^{2}-4ac}}{2a}");
  starmath("{{a} over {b}} ^ {2}", "{\\frac{a}{b}}^{2}");
  starmath("{N} rsub {s} rsup {P}", "N_{s}^{P}");
  starmath("C lsub 6 lsup 14", "{}_{6}^{14}C");
  starmath("sum from {k\"=\"0} to {n} {left (binom {n} {k} right ) {x} ^ {k}}",
           "\\sum_{k=0}^{n}\\left(\\genfrac{}{}{0pt}{}{n}{k}\\right)x^{k}");
  starmath("lllint from {C} to <?> {{1} over {z} dz}",
           "\\oiiint_{C}^{}\\frac{1}{z}dz");
  starmath(" from {n} to {m} {X}", "{}_{n}^{m}X");
  starmath("int {x dx}", "\\int xdx");
  starmath("lim from {n toward infinity} a_n", "\\lim_{n \\rightarrow \\infty}a_{n}");
  starmath("log {left (x right )}", "\\log\\left(x\\right)");
  starmath("cos {{nπx} over {L}}", "\\cos(\\frac{n \\pi x}{L})");
  starmath("sin^2 x + 1", "\\sin^{2} x+1");
  starmath("func f(x)", "\\operatorname{f}(x)");
  starmath("nroot 3 x + sqrt 2", "\\sqrt[3]{x}+\\sqrt{2}");
  starmath("abs {x} <= norm y", "\\left|x\\right| \\leq \\left\\|y\\right\\|");
  starmath("left lbrace a mline b right none", "\\left\\{a \\middle| b\\right.");
  starmath("\\(2x\"+\"1\\)", "(2x+1)");
  starmath("{x+y} underbrace {two}", "\\underbrace{x+y}_{two}");
  starmath("matrix {a # b ## c # d}", "\\begin{matrix}a&b\\\\c&d\\end{matrix}");
  starmath("stack {a # b}", "\\begin{aligned}a\\\\b\\end{aligned}");
  starmath("stack { x = 1 }", "x=1");
  starmath("a newline b", "\\begin{aligned}a\\\\b\\end{aligned}");
  starmath("vec v + widehat {ab}", "\\vec{v}+\\widehat{ab}");
  starmath("bold color red size 12 nitalic x", "\\boldsymbol{x}");
  starmath("color rgb 1 2 3 x", "x");
  starmath("\"where it holds\" x in setR", "\\text{where it holds}x \\in \\mathbb{R}");
  starmath("a ~ b %% a comment", "a\\ b");
}

// What does not follow the grammar still ends, and keeps what it says.
void verify_broken_starmath() {
  starmath("", "");
  starmath("{ a + ", "a+");
  starmath("a } b", "ab");
  starmath("left ( a", "\\left(a\\right.");
  starmath("a over", "\\frac{a}{}");
  starmath("right right a", "a");
  std::string deep;
  for (int i = 0; i < 100000; i++) deep += "{ sqrt ";
  require(starmath_to_latex(deep + "x").starts_with("\\sqrt"),
          "a command nested past the limit converts up to it");
}

// The item of a Writer document's one formula object.
docv1::Document fold(const std::string& command) {
  grparse::DoclingMapper mapper;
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
  mapper.consume(event);
  event.Clear();
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  mapper.consume(event);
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

// A command that says nothing LaTeX can set keeps its own text, so the item
// is never blank.
void verify_formula_without_latex_keeps_the_command() {
  const docv1::Document document = fold("<?>");
  require(document.texts_size() == 1 &&
              document.texts(0).formula().base().text() == "<?>",
          "a command with no LaTeX stays as written");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_latex_test", "ok", {
      verify_starmath,
      verify_broken_starmath,
      verify_formula_item,
      verify_formula_without_latex_keeps_the_command,
  });
}
