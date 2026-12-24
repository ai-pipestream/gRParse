// The LaTeX export, unit by unit: the escape map, the title hoist and
// preamble, the section-command mapping and its clamp, list environments and
// their indent, code and formula shapes, the floated tabular, the picture
// placeholder, and the placeholder comments for unmappable items. Cross-
// renderer properties (purity, layer exclusion, captions rendering once)
// live in render_determinism_test.cpp and document_render_test.cpp.

#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/document_render.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;

using grparse_test::add_cell;
using grparse_test::add_code;
using grparse_test::add_group;
using grparse_test::add_heading;
using grparse_test::add_owned_group;
using grparse_test::add_owned_text;
using grparse_test::add_paragraph;
using grparse_test::add_picture;
using grparse_test::add_table;
using grparse_test::add_text;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

namespace {

// The fixed preamble every export opens with; the title line joins it ahead
// of the blank line before \begin{document} when the document has one.
const std::string kPreamble =
    "\\documentclass[11pt,a4paper]{article}\n"
    "\n"
    "\\usepackage[utf8]{inputenc} % allow utf-8 input\n"
    "\\usepackage[T1]{fontenc}    % use 8-bit T1 fonts\n"
    "\\usepackage{hyperref}       % hyperlinks\n"
    "\\usepackage{url}            % simple URL typesetting\n"
    "\\usepackage{booktabs}       % professional-quality tables\n"
    "\\usepackage{amsfonts}       % blackboard math symbols\n"
    "\\usepackage{nicefrac}       % compact symbols for 1/2, etc.\n"
    "\\usepackage{microtype}      % microtypography\n"
    "\\usepackage{xcolor}         % colors\n"
    "\\usepackage{graphicx}       % graphics\n"
    "\\usepackage[normalem]{ulem} % strikethrough\n";

std::string wrapped(const std::string& body) {
  return kPreamble + "\n\\begin{document}\n\n" + body + "\n\n\\end{document}";
}

void verify_an_empty_document_is_the_bare_skeleton() {
  require_equal(grparse::render_latex(base_document("empty.pdf")),
                kPreamble + "\n\\begin{document}\n\n\\end{document}",
                "an empty body renders the preamble around an empty document environment");
}

void verify_escaping_covers_every_special_character() {
  docv1::Document document = base_document("escape.tex");
  add_paragraph(&document, "#/body", "100% of {a_b} & $x #y \\ ~home ^2");
  require_equal(grparse::render_latex(document),
                wrapped("100\\% of \\{a\\_b\\} \\& \\$x \\#y \\textbackslash{} "
                        "\\textasciitilde{}home \\textasciicircum{}2"),
                "every LaTeX special character escapes, char by char");
}

void verify_the_title_hoists_into_the_preamble() {
  docv1::Document document = base_document("titled.tex");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE,
           "Quarterly Report");
  add_paragraph(&document, "#/body", "Body prose.");

  const std::string rendered = grparse::render_latex(document);
  require_equal(rendered,
                kPreamble + "\\title{Quarterly Report}\n"
                            "\n\\begin{document}\n"
                            "\n\\maketitle\n"
                            "\nBody prose.\n"
                            "\n\\end{document}",
                "the title moves to the preamble and \\maketitle opens the body");
  require_equal(rendered.find("Quarterly Report"), rendered.rfind("Quarterly Report"),
                "the title text renders once, in the preamble only");
}

void verify_a_nested_title_keeps_its_groups() {
  docv1::Document escaped = base_document("nested.tex");
  add_text(&escaped, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE,
           "A {B} C");
  add_paragraph(&escaped, "#/body", "After.");
  require_equal(grparse::render_latex(escaped),
                kPreamble + "\\title{A \\{B\\} C}\n"
                            "\n\\begin{document}\n"
                            "\n\\maketitle\n"
                            "\nAfter.\n"
                            "\n\\end{document}",
                "escaped braces stay inside the hoisted title");

  docv1::Document nested = base_document("raw-title.tex");
  add_text(&nested, "#/body", docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA,
           "\\title{A {B} C}");
  add_paragraph(&nested, "#/body", "Kept.");
  require_equal(grparse::render_latex(nested),
                kPreamble + "\\title{A {B} C}\n"
                            "\n\\begin{document}\n"
                            "\n\\maketitle\n"
                            "\n$$$$\n"
                            "\nKept.\n"
                            "\n\\end{document}",
                "a nested title group is hoisted whole and leaves the body");

  docv1::Document escaped_brace = base_document("escaped-brace-title.tex");
  add_text(&escaped_brace, "#/body", docv1::BaseTextItem::kFormula,
           docv1::DOC_ITEM_LABEL_FORMULA, "\\title{A \\{ B}");
  add_paragraph(&escaped_brace, "#/body", "Kept.");
  require_equal(grparse::render_latex(escaped_brace),
                kPreamble + "\\title{A \\{ B}\n"
                            "\n\\begin{document}\n"
                            "\n\\maketitle\n"
                            "\n$$$$\n"
                            "\nKept.\n"
                            "\n\\end{document}",
                "an escaped opening brace does not truncate the hoisted title");

  docv1::Document second = base_document("two-titles.tex");
  add_text(&second, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "First");
  add_text(&second, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "Second");
  add_paragraph(&second, "#/body", "Body.");
  const std::string rendered = grparse::render_latex(second);
  require(rendered.find("\\title{First}") != std::string::npos &&
              rendered.find("\\title{Second}") == std::string::npos &&
              rendered.find("Second") == std::string::npos &&
              rendered.find("Body.") != std::string::npos,
          "a second title is removed and does not replace the first");
}

void verify_section_headers_map_by_level_and_clamp() {
  docv1::Document document = base_document("levels.tex");
  add_heading(&document, "#/body", "Chapter", 1);
  add_heading(&document, "#/body", "Section", 2);
  add_heading(&document, "#/body", "Sub", 3);
  // The reference raises outside [1, 3]; the export clamps instead.
  add_heading(&document, "#/body", "Deep", 7);
  // An unset level counts as 1.
  add_heading(&document, "#/body", "Unset", 0);

  require_equal(grparse::render_latex(document),
                wrapped("\\section{Chapter}\n\n\\subsection{Section}\n\n"
                        "\\subsubsection{Sub}\n\n\\subsubsection{Deep}\n\n\\section{Unset}"),
                "levels 1-3 map to section/subsection/subsubsection and the rest clamp");
}

void verify_lists_choose_their_environment_and_indent() {
  docv1::Document document = base_document("lists.tex");
  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "alpha");
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "beta");
  const std::string nested =
      add_group(&document, list, docv1::GROUP_LABEL_ORDERED_LIST);
  add_text(&document, nested, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "one", 0, true);
  add_text(&document, nested, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "two", 0, true);

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{itemize}\n"
                        "\\item alpha\n"
                        "\\item beta\n"
                        "  \\begin{enumerate}\n"
                        "\\item one\n"
                        "\\item two\n"
                        "  \\end{enumerate}\n"
                        "\\end{itemize}"),
                "the first item's enumerated flag picks the environment and nested "
                "lists indent by two spaces per level");
}

// A list item the producer left outside any list group is re-homed into a
// synthesized one by the load normalization, exactly like the reference.
void verify_a_stray_list_item_gets_a_list() {
  docv1::Document document = base_document("stray.tex");
  add_text(&document, "#/body", docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "orphan");
  require_equal(grparse::render_latex(document),
                wrapped("\\begin{itemize}\n\\item orphan\n\\end{itemize}"),
                "a stray list item renders inside a synthesized itemize");
}

void verify_a_table_renders_as_a_floated_tabular() {
  docv1::Document document = base_document("table.tex");
  auto* table = add_table(&document, "#/body");
  table->add_captions()->set_ref(
      add_owned_text(&document, table->self_ref(), docv1::DOC_ITEM_LABEL_CAPTION,
                     "Fuel & rates"));
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(2);
  add_cell(data, nullptr, "Fuel", true, 0, 0);
  add_cell(data, nullptr, "Rate_per_mile", true, 0, 1);
  add_cell(data, nullptr, "Diesel", false, 1, 0);
  add_cell(data, nullptr, "0.9\navg", false, 1, 1);

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{table}[h]\n"
                        "\\caption{Fuel \\& rates}\n"
                        "\\begin{tabular}{|l|l|}\n"
                        "\\hline\n"
                        "Fuel & Rate\\_per\\_mile \\\\ \\hline\n"
                        "Diesel & 0.9 avg \\\\ \\hline\n"
                        "\\end{tabular}\n"
                        "\\end{table}"),
                "a table is a captioned table[h] float around a tabular with hlines, "
                "escaped cells, and newlines folded to spaces");
}

void verify_a_rich_cell_with_a_list_renders_the_environment_inline() {
  docv1::Document document = base_document("rich-list.tex");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(1);
  data->set_num_cols(2);
  add_cell(data, nullptr, "Teal", false, 0, 0);
  const std::string blocks =
      add_owned_group(&document, table->self_ref(), docv1::GROUP_LABEL_UNSPECIFIED);
  const std::string list = add_group(&document, blocks, docv1::GROUP_LABEL_LIST);
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "Pond");
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "Marsh");
  add_cell(data, nullptr, "", false, 0, 1)->mutable_ref()->set_ref(blocks);

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{table}[h]\n"
                        "\\begin{tabular}{|l|l|}\n"
                        "\\hline\n"
                        "Teal & \\begin{itemize} \\item Pond \\item Marsh \\end{itemize} "
                        "\\\\ \\hline\n"
                        "\\end{tabular}\n"
                        "\\end{table}"),
                "a rich cell's list keeps its itemize environment, folded onto the cell "
                "line");
}

void verify_a_rich_cell_with_a_nested_table_renders_a_bare_tabular() {
  docv1::Document document = base_document("rich-table.tex");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(1);
  data->set_num_cols(2);
  add_cell(data, nullptr, "Quack", false, 0, 0);
  const std::string blocks =
      add_owned_group(&document, table->self_ref(), docv1::GROUP_LABEL_UNSPECIFIED);
  auto* nested = add_table(&document, blocks);
  auto* nested_data = nested->mutable_data();
  nested_data->set_num_rows(1);
  nested_data->set_num_cols(2);
  add_cell(nested_data, nullptr, "Type", true, 0, 0);
  add_cell(nested_data, nullptr, "Sound", true, 0, 1);
  add_cell(data, nullptr, "", false, 0, 1)->mutable_ref()->set_ref(blocks);

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{table}[h]\n"
                        "\\begin{tabular}{|l|l|}\n"
                        "\\hline\n"
                        "Quack & \\begin{tabular}{|l|l|} \\hline Type & Sound \\\\ \\hline "
                        "\\end{tabular} \\\\ \\hline\n"
                        "\\end{tabular}\n"
                        "\\end{table}"),
                "a nested table renders as the bare tabular: no float wrapper can live "
                "inside a cell");
}

void verify_a_rich_cell_with_a_heading_renders_plain_text() {
  docv1::Document document = base_document("rich-heading.tex");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(1);
  data->set_num_cols(2);
  add_cell(data, nullptr, "1...", false, 0, 0);
  const std::string blocks =
      add_owned_group(&document, table->self_ref(), docv1::GROUP_LABEL_UNSPECIFIED);
  add_heading(&document, blocks, "Overview & details", 1);
  add_cell(data, nullptr, "", false, 0, 1)->mutable_ref()->set_ref(blocks);

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{table}[h]\n"
                        "\\begin{tabular}{|l|l|}\n"
                        "\\hline\n"
                        "1... & Overview \\& details \\\\ \\hline\n"
                        "\\end{tabular}\n"
                        "\\end{table}"),
                "a heading inside a cell degrades to its escaped text, never a section "
                "command");
}

void verify_formulas_wrap_in_math_delimiters() {
  docv1::Document document = base_document("math.tex");
  add_text(&document, "#/body", docv1::BaseTextItem::kFormula,
           docv1::DOC_ITEM_LABEL_FORMULA, "E = mc^2");
  // Undecoded but with a source form: the reference's comment placeholder.
  const std::string undecoded = add_text(&document, "#/body", docv1::BaseTextItem::kFormula,
                                         docv1::DOC_ITEM_LABEL_FORMULA, "");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_formula()
      ->mutable_base()
      ->set_orig("![equation](img.png)");

  require_equal(grparse::render_latex(document),
                wrapped("$$E = mc^2$$\n\n% formula-not-decoded"),
                "formulas wrap in $$..$$ unescaped, undecoded ones leave a comment");

  // Inside an inline group a formula takes the inline $..$ form.
  docv1::Document inline_doc = base_document("inline.tex");
  const std::string group =
      add_group(&inline_doc, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&inline_doc, group, "see");
  add_text(&inline_doc, group, docv1::BaseTextItem::kFormula,
           docv1::DOC_ITEM_LABEL_FORMULA, "x^2");
  require_equal(grparse::render_latex(inline_doc), wrapped("see $x^2$"),
                "an inline formula wraps in single dollars");
}

docv1::Document formula_document(const std::string& latex) {
  docv1::Document document = base_document("math.tex");
  add_text(&document, "#/body", docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA,
           latex);
  return document;
}

// The preamble lines an export adds for this formula after the fixed list.
std::string packages_for(const std::string& latex) {
  const std::string rendered = grparse::render_latex(formula_document(latex));
  require(rendered.starts_with(kPreamble), "the fixed package list opens the preamble");
  const std::string tail = "\n\\begin{document}\n\n$$" + latex + "$$\n\n\\end{document}";
  require(rendered.ends_with(tail), "the formula is the body: " + rendered);
  return rendered.substr(kPreamble.size(), rendered.size() - kPreamble.size() - tail.size());
}

void verify_formulas_bring_the_packages_they_need() {
  const std::string amsmath =
      "\\usepackage{amsmath}        % math environments and text\n";
  const std::string amssymb = "\\usepackage{amssymb}        % math symbols\n";
  for (const std::string_view latex :
       {"\\text{if }x", "\\begin{aligned}a\\\\b\\end{aligned}",
        "\\begin{matrix}a&b\\end{matrix}", "\\overset{a}{b}",
        "\\genfrac{}{}{0pt}{}{n}{k}", "\\operatorname{f}(x)", "\\boldsymbol{x}",
        "\\iint x"}) {
    require_equal(packages_for(std::string(latex)), amsmath, latex);
  }
  require_equal(packages_for("a \\leqslant b"), amssymb, "a symbol of amssymb");
  require_equal(packages_for("a \\square b"), amssymb, "the square of amssymb");
  for (const std::string_view latex : {"a \\lesssim b", "a \\gtrsim b", "a \\nleq b", "a \\ngeq b"}) {
    require_equal(packages_for(std::string(latex)), amssymb, latex);
  }
  // amsfonts, which every document loads, has these.
  require_equal(packages_for("a \\sqsubset b \\sqsupset 10 \\mho \\not\\ni c"), "",
                "symbols of amsfonts");
  // A character no command stands for is defined, once for the document.
  require_equal(packages_for("Β+Α+Β"),
                "\\usepackage{newunicodechar} % characters without a command\n"
                "\\newunicodechar{Α}{\\ensuremath{\\mathrm{A}}}\n"
                "\\newunicodechar{Β}{\\ensuremath{\\mathrm{B}}}\n",
                "characters without a command");
  require_equal(packages_for("\\text{a} \\nmid b"), amsmath + amssymb,
                "each package once, amsmath first");
  require_equal(packages_for("\\cancel{x}"),
                "\\usepackage{cancel}         % struck out math\n", "struck out math");
  require_equal(packages_for("\\oiint_{S}x"),
                "\\usepackage{esint}          % surface integrals\n", "a surface integral");
  require_equal(packages_for("\\oiiint_{V}x"),
                amsmath + "\\providecommand{\\oiiint}"
                          "{\\mathop{\\bigcirc\\mkern-27mu\\iiint}\\nolimits}\n",
                "a volume integral has no package and is defined");
  // What the fixed list covers adds nothing, nor does a name after an escaped
  // backslash or in an environment of the kernel.
  for (const std::string_view latex :
       {"\\frac{a}{b}", "\\mathbb{R}", "\\left(\\sum_{i}\\right)", "a\\\\text",
        "\\begin{array}{c}a\\end{array}", "\\textbf{a}", "a\\"}) {
    require_equal(packages_for(std::string(latex)), "", latex);
  }
  // Only formulas count: the text of a paragraph is escaped.
  docv1::Document prose = base_document("prose.tex");
  add_paragraph(&prose, "#/body", "\\text{x}");
  require_equal(grparse::render_latex(prose),
                wrapped("\\textbackslash{}text\\{x\\}"), "prose brings no package");
}

void verify_code_uses_verbatim_blocks_and_inline_texttt() {
  docv1::Document document = base_document("code.tex");
  add_code(&document, "#/body", "if (a & b) { return \"x\"; } // a#b",
           docv1::CODE_LANGUAGE_LABEL_C_PLUS_PLUS);
  const std::string group = add_group(&document, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, group, "call");
  add_code(&document, group, "#define X 1", docv1::CODE_LANGUAGE_LABEL_C);
  add_code(&document, group, "a#b", docv1::CODE_LANGUAGE_LABEL_C);

  const std::string rendered = grparse::render_latex(document);
  require_equal(rendered,
                wrapped("\\begin{verbatim}\nif (a & b) { return \"x\"; } // a#b\n\\end{verbatim}\n\n"
                        "call \\texttt{\\#define X 1} \\texttt{a\\#b}"),
                "block code is verbatim and unescaped; inline code is \\texttt with "
                "only the macro parameter character escaped by a single backslash");
  require(rendered.find("\\\\#") == std::string::npos,
          "inline code does not emit two backslashes before #");
}

void verify_a_float_keeps_its_footnote() {
  docv1::Document table_doc = base_document("noted.tex");
  auto* table = add_table(&table_doc, "#/body");
  auto* row = table->mutable_data()->add_grid();
  add_cell(table->mutable_data(), row, "A", false, 0, 0);
  table->add_footnotes()->set_ref(
      add_owned_text(&table_doc, table->self_ref(), docv1::DOC_ITEM_LABEL_FOOTNOTE, "see #1"));
  require(grparse::render_latex(table_doc).find("{\\footnotesize see \\#1\\par}") !=
              std::string::npos,
          "a table footnote renders inside the float, escaped");

  docv1::Document picture_doc = base_document("noted-fig.tex");
  auto* picture = add_picture(&picture_doc, "#/body", "figs/one.png");
  picture->add_footnotes()->set_ref(
      add_owned_text(&picture_doc, picture->self_ref(), docv1::DOC_ITEM_LABEL_FOOTNOTE, "note"));
  const std::string latex = grparse::render_latex(picture_doc);
  require(latex.find("{\\footnotesize note\\par}") != std::string::npos &&
              latex.find("{\\footnotesize note\\par}") < latex.find("\\end{figure}"),
          "a picture footnote renders inside the figure");
  require(latex.find("{\\footnotesize note\\par}") == latex.rfind("{\\footnotesize note\\par}"),
          "the footnote is not also emitted as body text");
}

void verify_a_picture_is_a_figure_with_the_placeholder() {
  docv1::Document document = base_document("fig.tex");
  auto* figure = add_picture(&document, "#/body", "figs/one.png");
  figure->add_captions()->set_ref(add_owned_text(&document, figure->self_ref(),
                                                 docv1::DOC_ITEM_LABEL_CAPTION, "A chart"));
  figure->mutable_meta()->mutable_description()->set_text("a bar chart of sales");
  auto* prediction = figure->mutable_meta()->mutable_classification()->add_predictions();
  prediction->set_class_name("bar_chart");

  require_equal(grparse::render_latex(document),
                wrapped("\\begin{figure}[h]\n"
                        "% image\n"
                        "\\caption{A chart}\n"
                        "% annotation[classification]: bar chart\n"
                        "% annotation[description]: a bar chart of sales\n"
                        "\\end{figure}"),
                "a picture is a figure float with the placeholder, its caption, and "
                "its annotations as comments");
}

void verify_missing_items_degrade_to_comments() {
  docv1::Document document = base_document("forms.tex");
  const std::string kv_ref = "#/key_value_items/0";
  auto* kv = document.add_key_value_items();
  kv->set_self_ref(kv_ref);
  kv->mutable_parent()->set_ref("#/body");
  kv->set_label(docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION);
  kv->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_body()->add_children()->set_ref(kv_ref);
  const std::string form_ref = "#/form_items/0";
  auto* form = document.add_form_items();
  form->set_self_ref(form_ref);
  form->mutable_parent()->set_ref("#/body");
  form->set_label(docv1::DOC_ITEM_LABEL_FORM);
  form->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_body()->add_children()->set_ref(form_ref);

  require_equal(grparse::render_latex(document),
                wrapped("% missing-key-value-item\n\n% missing-form-item"),
                "key-value and form items degrade to the reference's comments");
}

void verify_a_non_body_layer_item_inside_a_group_stays_out() {
  docv1::Document document = base_document("layers.tex");
  const std::string chapter = add_group(&document, "#/body", docv1::GROUP_LABEL_CHAPTER);
  add_paragraph(&document, chapter, "kept");
  add_paragraph(&document, chapter, "dropped");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  require_equal(grparse::render_latex(document), wrapped("kept"),
                "the layer filter reaches inside groups, not just the body root");
}

void verify_formatting_and_hyperlinks_wrap_the_escaped_text() {
  docv1::Document document = base_document("fmt.tex");
  add_paragraph(&document, "#/body", "plain");
  const std::string bold = add_paragraph(&document, "#/body", "bold_text");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->mutable_formatting()
      ->set_bold(true);
  const std::string both = add_paragraph(&document, "#/body", "both");
  auto* base = document.mutable_texts(document.texts_size() - 1)
                   ->mutable_text()
                   ->mutable_base();
  base->mutable_formatting()->set_bold(true);
  base->mutable_formatting()->set_italic(true);
  const std::string link = add_paragraph(&document, "#/body", "link here");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->set_hyperlink("https://EXAMPLE.com/a_b");

  require_equal(grparse::render_latex(document),
                wrapped("plain\n\n"
                        "\\textbf{bold\\_text}\n\n"
                        "\\textit{\\textbf{both}}\n\n"
                        "\\href{https://example.com/a\\_b}{link here}"),
                "formatting wraps innermost-first and the hyperlink normalizes and "
                "escapes its target");
}

// docling-core #920: a hyperlink with an unsafe scheme keeps only its text.
void verify_an_unsafe_hyperlink_keeps_only_its_text() {
  docv1::Document document = base_document("unsafe.tex");
  add_paragraph(&document, "#/body", "c");
  document.mutable_texts(0)->mutable_text()->mutable_base()->set_hyperlink(
      "javascript:alert(1)");
  require_equal(grparse::render_latex(document), wrapped("c"),
                "an unsafe hyperlink scheme renders no \\href");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("latex-renderer-test", "ok", {
      verify_an_empty_document_is_the_bare_skeleton,
      verify_escaping_covers_every_special_character,
      verify_the_title_hoists_into_the_preamble,
      verify_a_nested_title_keeps_its_groups,
      verify_section_headers_map_by_level_and_clamp,
      verify_lists_choose_their_environment_and_indent,
      verify_a_stray_list_item_gets_a_list,
      verify_a_table_renders_as_a_floated_tabular,
      verify_a_rich_cell_with_a_list_renders_the_environment_inline,
      verify_a_rich_cell_with_a_nested_table_renders_a_bare_tabular,
      verify_a_rich_cell_with_a_heading_renders_plain_text,
      verify_formulas_wrap_in_math_delimiters,
      verify_formulas_bring_the_packages_they_need,
      verify_code_uses_verbatim_blocks_and_inline_texttt,
      verify_a_float_keeps_its_footnote,
      verify_a_picture_is_a_figure_with_the_placeholder,
      verify_missing_items_degrade_to_comments,
      verify_a_non_body_layer_item_inside_a_group_stays_out,
      verify_formatting_and_hyperlinks_wrap_the_escaped_text,
      verify_an_unsafe_hyperlink_keeps_only_its_text,
  });
}
