// The html, doctags, doclang and vtt exports, and what every export leaves out
// or renders once.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>

#include "grparse/document_render.h"
#include "support/check.h"

namespace document_render_test {

namespace {

// The DocLang cases below state picture uris, which the export writes in the
// referenced image mode (its default is docling's placeholder).
grparse::DoclangOptions doclang_referenced() {
  grparse::DoclangOptions options;
  options.image_mode = grparse::DoclangOptions::ImageMode::kReferenced;
  return options;
}

}  // namespace

void verify_html_renders_structure_and_escapes() {
  docv1::Document document = base_document("page & doc.pdf");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle,
           docv1::DOC_ITEM_LABEL_TITLE, "T<i>tle");
  add_text(&document, "#/body", docv1::BaseTextItem::kSectionHeader,
           docv1::DOC_ITEM_LABEL_SECTION_HEADER, "Deep", 2);
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "A & B < C > D");

  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_ORDERED_LIST);
  add_text(&document, list, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "one", 0, true);
  const std::string nested = add_group(&document, list, docv1::GROUP_LABEL_LIST);
  add_text(&document, nested, docv1::BaseTextItem::kListItem,
           docv1::DOC_ITEM_LABEL_LIST_ITEM, "sub");

  auto* table = add_table(&document, "#/body");
  table->add_captions()->set_ref(add_caption(&document, table->self_ref(), "Spans"));
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(2);
  // The header cell spans both columns; the grid mirrors it into each
  // covered position, as the table-structure and office folds do.
  auto* header_row = data->add_grid();
  grid_cell(data, header_row, "H", true, 0, 0, 1, 2);
  header_row->add_cells()->CopyFrom(data->table_cells(0));
  auto* body_row = data->add_grid();
  grid_cell(data, body_row, "a", false, 1, 0);
  grid_cell(data, body_row, "b", false, 1, 1);

  auto* figure = add_picture(&document, "#/body", "figs/one.png");
  figure->add_captions()->set_ref(
      add_caption(&document, figure->self_ref(), "Says \"hi\""));
  add_picture(&document, "#/body", "");

  add_code(&document, "#/body", "<tag>&</tag>", docv1::CODE_LANGUAGE_LABEL_XML);
  add_text(&document, "#/body", docv1::BaseTextItem::kFormula,
           docv1::DOC_ITEM_LABEL_FORMULA, "x < y");

  const std::string html = grparse::render_html(document);
  require_contains(html,
                   "<!DOCTYPE html>\n<html>\n<head><meta charset=\"UTF-8\"/>"
                   "<title>page &amp; doc.pdf</title></head>\n<body>\n",
                   "html document skeleton");
  require(html.find("</body>\n</html>") == html.size() - std::string("</body>\n</html>").size(),
          "html must close the skeleton it opened:\n" + html);
  require_contains(html, "<h1>T&lt;i&gt;tle</h1>", "escaped h1 title");
  require_contains(html, "<h3>Deep</h3>", "level 2 section header maps to h3");
  require_contains(html, "<p>A &amp; B &lt; C &gt; D</p>", "escaped paragraph");
  require_contains(html, "<ol><li>one</li><li><ul><li>sub</li></ul></li></ol>",
                   "ordered list with nested unordered list");
  require_contains(html,
                   "<table><caption>Spans</caption><tbody>"
                   "<tr><th colspan=\"2\">H</th></tr>"
                   "<tr><td>a</td><td>b</td></tr></tbody></table>",
                   "table with caption, header cell, and colspan");
  require_contains(html,
                   "<figure><img src=\"figs/one.png\" alt=\"Says &quot;hi&quot;\"/>"
                   "<figcaption>Says \"hi\"</figcaption></figure>",
                   "figure with attribute-escaped alt and figcaption");
  require_contains(html, "<figure><!-- image --></figure>",
                   "figure with no reference degrades to the image placeholder");
  require_contains(html, "<pre><code class=\"language-xml\">&lt;tag&gt;&amp;&lt;/tag&gt;</code></pre>",
                   "escaped code block");
  require_contains(html, "<div class=\"formula\">x &lt; y</div>", "escaped formula block");
}

// Only the body layer (and the unspecified default) may render: notes and
// invisible items are deliberate non-default layers and must stay out of
// every export.
void verify_non_body_layers_are_excluded() {
  docv1::Document document = base_document("layers.pdf");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "visible body");

  // A speaker-notes text item on the notes layer.
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "speaker notes");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->set_content_layer(docv1::CONTENT_LAYER_NOTES);

  // A hidden-sheet group on the invisible layer, holding a text child.
  const std::string sheet =
      add_group(&document, "#/body", docv1::GROUP_LABEL_SHEET);
  document.mutable_groups(document.groups_size() - 1)
      ->set_content_layer(docv1::CONTENT_LAYER_INVISIBLE);
  add_text(&document, sheet, docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "hidden cell");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->set_content_layer(docv1::CONTENT_LAYER_INVISIBLE);

  // An item left on the unspecified layer renders like body content.
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "default layer");
  document.mutable_texts(document.texts_size() - 1)
      ->mutable_text()
      ->mutable_base()
      ->set_content_layer(docv1::CONTENT_LAYER_UNSPECIFIED);

  const std::string markdown = grparse::render_markdown(document);
  const std::string html = grparse::render_html(document);
  const std::string doctags = grparse::render_doctags(document);
  const std::string doclang = grparse::render_doclang(document);
  const std::string latex = grparse::render_latex(document);
  for (const auto& [name, rendered] :
       {std::pair<std::string, const std::string&>{"markdown", markdown},
        {"html", html},
        {"doctags", doctags},
        {"doclang", doclang},
        {"latex", latex}}) {
    require_contains(rendered, "visible body", name + " keeps body items");
    require_contains(rendered, "default layer",
                     name + " treats the unspecified layer as body");
    require(!rendered.contains("speaker notes"),
            name + " must exclude notes-layer items:\n" + rendered);
    require(!rendered.contains("hidden cell"),
            name + " must exclude invisible-layer items:\n" + rendered);
  }
}

void verify_captions_render_once() {
  // A caption that is both claimed by its table and linked under the body
  // must render with the table only, never as a second paragraph.
  docv1::Document document = base_document("caption.pdf");
  auto* table = add_table(&document, "#/body");
  const std::string caption_ref =
      add_caption(&document, table->self_ref(), "Only once");
  table->add_captions()->set_ref(caption_ref);
  document.mutable_body()->add_children()->set_ref(caption_ref);
  auto* data = table->mutable_data();
  data->set_num_rows(1);
  data->set_num_cols(1);
  grid_cell(data, data->add_grid(), "x", true, 0, 0);

  const std::string markdown = grparse::render_markdown(document);
  require(markdown == "Only once\n\n| x   |\n|-----|",
          "caption must render exactly once:\n" + markdown);
  const std::string html = grparse::render_html(document);
  require(html.find("Only once") == html.rfind("Only once"),
          "html caption must render exactly once:\n" + html);
}

// A picture description must surface in the human-readable exports whether
// it rides the meta field or the annotation list, and the meta field wins
// when both are present.
void verify_picture_descriptions_surface_in_exports() {
  // Meta only.
  docv1::Document meta_only = base_document("meta.pdf");
  auto* meta_picture = add_picture(&meta_only, "#/body", "fig.png");
  meta_picture->mutable_meta()->mutable_description()->set_text(
      "A bar chart of quarterly sales");
  // Markdown positions every picture with the placeholder (the export's
  // default image mode) and prints the description as the meta paragraph
  // after it.
  const std::string meta_markdown = grparse::render_markdown(meta_only);
  require_contains(meta_markdown,
                   "<!-- image -->\n\nA bar chart of quarterly sales",
                   "markdown surfaces the meta description under the image");
  require_contains(grparse::render_html(meta_only),
                   "<figure><img src=\"fig.png\" alt=\"Image\"/>"
                   "<p>A bar chart of quarterly sales</p></figure>",
                   "html surfaces the meta description inside the figure");
  require_contains(grparse::render_doclang(meta_only, doclang_referenced()),
                   "<picture uri=\"fig.png\">\n"
                   "    <description>A bar chart of quarterly sales</description>\n"
                   "  </picture>",
                   "doclang nests the meta description in the picture");

  // Annotations only.
  docv1::Document annotation_only = base_document("annotation.pdf");
  auto* annotated = add_picture(&annotation_only, "#/body", "fig.png");
  auto* annotation = annotated->add_annotations()->mutable_description();
  annotation->set_text("An annotated diagram");
  // Markdown does not: the wire annotation list is a projection of meta that
  // the exports drop, exactly as the canonical JSON export drops it.
  const std::string annotation_markdown = grparse::render_markdown(annotation_only);
  require(annotation_markdown == "<!-- image -->",
          "markdown must ignore the wire annotation projection:\n" +
              annotation_markdown);
  require_contains(grparse::render_html(annotation_only),
                   "<p>An annotated diagram</p>",
                   "html falls back to the annotation description");
  require_contains(grparse::render_doclang(annotation_only),
                   "<description>An annotated diagram</description>",
                   "doclang falls back to the annotation description");

  // Both: the meta field wins.
  docv1::Document both = base_document("both.pdf");
  auto* both_picture = add_picture(&both, "#/body", "fig.png");
  both_picture->mutable_meta()->mutable_description()->set_text("meta text");
  both_picture->add_annotations()->mutable_description()->set_text(
      "annotation text");
  const std::string both_markdown = grparse::render_markdown(both);
  require_contains(both_markdown, "<!-- image -->\n\nmeta text",
                   "markdown prefers the meta description");
  require(!both_markdown.contains("annotation text"),
          "markdown must not also render the annotation description:\n" +
              both_markdown);

  // A caption keeps its figcaption and the description joins it as a
  // paragraph; a description on a picture with no image still renders.
  docv1::Document captioned = base_document("captioned.pdf");
  auto* figure = add_picture(&captioned, "#/body", "fig.png");
  figure->add_captions()->set_ref(
      add_caption(&captioned, figure->self_ref(), "Figure 1"));
  figure->mutable_meta()->mutable_description()->set_text("described");
  require_contains(grparse::render_html(captioned),
                   "<figcaption>Figure 1<p>described</p></figcaption>",
                   "html appends the description inside the figcaption");
  docv1::Document imageless = base_document("imageless.pdf");
  add_picture(&imageless, "#/body", "")
      ->mutable_meta()
      ->mutable_description()
      ->set_text("no image here");
  require_contains(grparse::render_markdown(imageless),
                   "<!-- image -->\n\nno image here",
                   "markdown keeps the description under the placeholder");
}

void verify_doctags_renders_every_item_type() {
  const std::string doctags = grparse::render_doctags(rich_document());
  const std::string expected =
      "<doctag><title>Quarterly Report</title>\n"
      "<section_header_level_1>Overview</section_header_level_1>\n"
      "<text>Plain body text.</text>\n"
      "<unordered_list><list_item>alpha</list_item>\n"
      "<list_item>beta</list_item>\n"
      "<list_item><ordered_list><list_item>one</list_item>\n"
      "<list_item>two</list_item>\n"
      "</ordered_list></list_item>\n"
      "</unordered_list>\n"
      "<otsl><ched>Fuel<ched>Rate|Unit<nl><fcel>Diesel<fcel>0.9<nl>"
      "<caption>Fuel table</caption></otsl>\n"
      "<code><_Python_>print('hi')</code>\n"
      "<formula>E = mc^2</formula>\n"
      "<formula></formula>\n"
      "<picture><caption>A chart</caption></picture>\n"
      "<checkbox_selected>Done</checkbox_selected>\n"
      "<key_value_region></key_value_region>\n"
      "</doctag>";
  require(doctags == expected,
          "doctags export differs from the docling-parity expectation:\n" + doctags);
}

void verify_doctags_otsl_spans_and_locations() {
  docv1::Document document = base_document("spans.pdf");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(200.0);
  page.mutable_size()->set_height(100.0);

  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "hello");
  add_prov_to_last_text(&document, 1, 20.0, 10.0, 100.0, 30.0);

  // A 2x3 grid via flat cells: "A" spans two rows, "B" spans two columns.
  // Continuations must emit <ucel> under the vertical span and <lcel> after
  // the horizontal one.
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(3);
  const auto cell = [&data](const std::string& text, int row, int row_span, int col,
                            int col_span) {
    auto* added = data->add_table_cells();
    added->set_text(text);
    added->set_row_span(row_span);
    added->set_col_span(col_span);
    added->set_start_row_offset_idx(row);
    added->set_end_row_offset_idx(row + row_span);
    added->set_start_col_offset_idx(col);
    added->set_end_col_offset_idx(col + col_span);
  };
  cell("A", 0, 2, 0, 1);
  cell("B", 0, 1, 1, 2);
  cell("C", 1, 1, 1, 1);
  cell("D", 1, 1, 2, 1);

  // A 2x2 grid fully covered by one spanning cell: every continuation of a
  // two-dimensional span is <xcel>.
  auto* cross = add_table(&document, "#/body");
  auto* cross_data = cross->mutable_data();
  cross_data->set_num_rows(2);
  cross_data->set_num_cols(2);
  auto* wide = cross_data->add_table_cells();
  wide->set_text("E");
  wide->set_row_span(2);
  wide->set_col_span(2);
  wide->set_end_row_offset_idx(2);
  wide->set_end_col_offset_idx(2);

  const std::string doctags = grparse::render_doctags(document);
  const std::string expected =
      "<doctag><text><loc_50><loc_50><loc_250><loc_150>hello</text>\n"
      "<otsl><fcel>A<fcel>B<lcel><nl><ucel><fcel>C<fcel>D<nl></otsl>\n"
      "<otsl><fcel>E<xcel><nl><xcel><xcel><nl></otsl>\n"
      "</doctag>";
  require(doctags == expected,
          "doctags OTSL spans or locations differ:\n" + doctags);
}

void verify_doclang_renders_grpc_xml_vocabulary() {
  const std::string doclang = grparse::render_doclang(rich_document(), doclang_referenced());
  const std::string expected =
      "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">\n"
      "  <title>Quarterly Report</title>\n"
      "  <section-header level=\"1\">Overview</section-header>\n"
      "  <paragraph>Plain body text.</paragraph>\n"
      "  <list ordered=\"false\">\n"
      "    <list-item>alpha</list-item>\n"
      "    <list-item>beta</list-item>\n"
      "    <list ordered=\"true\">\n"
      "      <list-item ordinal=\"1\">one</list-item>\n"
      "      <list-item ordinal=\"2\">two</list-item>\n"
      "    </list>\n"
      "  </list>\n"
      "  <caption>Fuel table</caption>\n"
      "  <table>\n"
      "    <tr>\n"
      "      <th>Fuel</th>\n"
      "      <th>Rate|Unit</th>\n"
      "    </tr>\n"
      "    <tr>\n"
      "      <td>Diesel</td>\n"
      "      <td>0.9</td>\n"
      "    </tr>\n"
      "  </table>\n"
      "  <code language=\"python\">print('hi')</code>\n"
      "  <formula>E = mc^2</formula>\n"
      "  <formula></formula>\n"
      "  <caption>A chart</caption>\n"
      "  <picture uri=\"figure1.png\"/>\n"
      "  <picture/>\n"
      "  <paragraph>Done</paragraph>\n"
      "  <!-- key-value item omitted -->\n"
      "</doclang>";
  require(doclang == expected,
          "doclang export differs from the round-trip vocabulary:\n" + doclang);
  // The structural bar: the root element grpc-xml's sniffer keys on.
  require(doclang.starts_with("<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">"),
          "doclang export must declare the NS_DOCLANG root");
}

void verify_doclang_escapes_xml_content() {
  docv1::Document document = base_document("escape.pdf");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "A & B < C > D");
  auto* figure = add_picture(&document, "#/body", "figs/a&b.png");
  figure->add_captions()->set_ref(add_caption(&document, figure->self_ref(), "Q \"quoted\""));
  const std::string doclang = grparse::render_doclang(document, doclang_referenced());
  require(doclang.contains("<paragraph>A &amp; B &lt; C &gt; D</paragraph>"),
          "doclang text content must be XML-escaped:\n" + doclang);
  require(doclang.contains("<picture uri=\"figs/a&amp;b.png\"/>"),
          "doclang attributes must be XML-escaped:\n" + doclang);
  require(doclang.contains("<caption>Q \"quoted\"</caption>"),
          "quotes in element text need no escaping:\n" + doclang);
}

// XML 1.0 has no C0 controls other than TAB, LF and CR, no U+FFFE/U+FFFF and
// no malformed UTF-8: each degrades to U+FFFD, so a Word soft break or a stray
// BEL from an office cell cannot make the DocLang document ill-formed.
void verify_doclang_replaces_non_xml_characters() {
  docv1::Document document = base_document("controls.docx");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT,
           "soft\x0b" "break\x07" "bell\x0c" "feed\xff" "byte\xEF\xBF\xBF" "end\t\xC3\xA9");
  add_code(&document, "#/body", "x", docv1::CODE_LANGUAGE_LABEL_UNKNOWN);
  document.mutable_texts(1)->mutable_code()->set_code_language_raw("c\x01\"\n");
  require_contains(grparse::render_doclang(document),
                   "<paragraph>soft\uFFFDbreak\uFFFDbell\uFFFDfeed\uFFFDbyte\uFFFDend\t\u00E9"
                   "</paragraph>",
                   "doclang replaces characters outside the XML Char production");
  require_contains(grparse::render_doclang(document), "<code language=\"c\uFFFD&quot;&#10;\">",
                   "doclang attributes replace controls and keep LF as a reference");
}

namespace {

// Appends one track-timed text item; extra_collector_source prepends a
// CollectorSource entry to prove the renderer scans past attribution.
void add_timed_text(docv1::Document* document, const std::string& text,
                    double start, double end, const std::string& voice,
                    const std::string& identifier, bool extra_collector_source = false) {
  add_text(document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, text);
  auto* base = document->mutable_texts(document->texts_size() - 1)
                   ->mutable_text()
                   ->mutable_base();
  if (extra_collector_source) {
    base->add_source()->mutable_collector()->set_collector("asr");
  }
  auto* track = base->add_source()->mutable_track();
  track->set_start_time(start);
  track->set_end_time(end);
  if (!voice.empty()) track->set_voice(voice);
  if (!identifier.empty()) track->set_identifier(identifier);
}

}  // namespace

void verify_vtt_renders_timed_cues() {
  docv1::Document document = base_document("meeting.wav");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle,
           docv1::DOC_ITEM_LABEL_TITLE, "Meeting");
  add_timed_text(&document, "Hello there", 1.5, 3.25, "Alice", "", true);
  // An untimed text item produces no cue.
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "no timing");
  add_timed_text(&document, "line one", 10.0, 12.0, "", "cue-3");
  add_timed_text(&document, "line two", 10.0, 12.0, "", "cue-3");
  // Past one hour, with a fractional end that must round into the seconds
  // field instead of printing a four-digit millisecond count.
  add_timed_text(&document, "Later cue", 3725.5, 3727.0, "", "");
  add_timed_text(&document, "Rounded", 7199.999, 7199.9996, "", "");

  const std::string vtt = grparse::render_vtt(document);
  const std::string expected =
      "WEBVTT Meeting\n"
      "\n"
      "00:00:01.500 --> 00:00:03.250\n"
      "<v Alice>Hello there</v>\n"
      "\n"
      "cue-3\n"
      "00:00:10.000 --> 00:00:12.000\n"
      "line one\n"
      "line two\n"
      "\n"
      "01:02:05.500 --> 01:02:07.000\n"
      "Later cue\n"
      "\n"
      "01:59:59.999 --> 02:00:00.000\n"
      "Rounded";
  require(vtt == expected, "vtt export differs:\n" + vtt);

  require(grparse::render_vtt(base_document("silence.wav")) == "WEBVTT",
          "a document with no timed items renders the bare WEBVTT header");
}

}  // namespace document_render_test

