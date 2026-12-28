// Content inside content: hosts, inline runs, footnotes and captions.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>

#include "grparse/document_render.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace doclang_renderer_test {

namespace {

// The mutable base of a text arena entry the builder wrote as a plain text.
docv1::TextItemBase* text_base_at(docv1::Document* document, const std::string& ref) {
  const std::string prefix = "#/texts/";
  require(ref.starts_with(prefix), "fixture ref must name the text arena");
  auto* item = document->mutable_texts(std::stoi(ref.substr(prefix.size())));
  return item->item_case() == docv1::BaseTextItem::kListItem
             ? item->mutable_list_item()->mutable_base()
             : item->mutable_text()->mutable_base();
}

// A group held by a text item (a host): it lives in the group
// arena with the host as its parent and is linked as the host's child, never
// under the body.
std::string add_hosted_group(docv1::Document* document, const std::string& host,
                             docv1::GroupLabel label) {
  const std::string ref = add_owned_group(document, host, label);
  text_base_at(document, host)->add_children()->set_ref(ref);
  return ref;
}

// A plain text child of a host: owned by the host, linked as its child, never
// under the body.
std::string add_hosted_paragraph(docv1::Document* document, const std::string& host,
                                 const std::string& text) {
  const std::string ref = add_owned_text(document, host, docv1::DOC_ITEM_LABEL_TEXT, text);
  text_base_at(document, host)->add_children()->set_ref(ref);
  return ref;
}

// A field region holding one field item whose key and value are its two text
// children, hosted by `host` (a text item).
void add_hosted_field_region(docv1::Document* document, const std::string& host,
                             const std::string& key, const std::string& value) {
  const std::string region_ref =
      "#/field_regions/" + std::to_string(document->field_regions_size());
  const std::string field_ref = "#/field_items/" + std::to_string(document->field_items_size());
  auto* region = document->add_field_regions();
  region->set_self_ref(region_ref);
  region->mutable_parent()->set_ref(host);
  region->set_label(docv1::DOC_ITEM_LABEL_FIELD_REGION);
  region->set_content_layer(docv1::CONTENT_LAYER_BODY);
  region->add_children()->set_ref(field_ref);
  text_base_at(document, host)->add_children()->set_ref(region_ref);
  auto* field = document->add_field_items();
  field->set_self_ref(field_ref);
  field->mutable_parent()->set_ref(region_ref);
  field->set_label(docv1::DOC_ITEM_LABEL_FIELD_ITEM);
  field->set_content_layer(docv1::CONTENT_LAYER_BODY);
  for (const auto& [label, text] : {std::pair{docv1::DOC_ITEM_LABEL_FIELD_KEY, key},
                                    std::pair{docv1::DOC_ITEM_LABEL_FIELD_VALUE, value}}) {
    field->add_children()->set_ref(add_owned_text(document, field_ref, label, text));
  }
}

}  // namespace

// A host: a footnote (or any text) with no text of
// its own whose first child is an inline group of runs. The runs belong
// inside the host's element, after any text the host has, exactly once;
// later children follow the host as siblings.
void verify_a_host_renders_its_inline_runs_inside_its_element() {
  docv1::Document document = base_document("host.pdf");
  const std::string note = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  const std::string runs = add_hosted_group(&document, note, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "① ");
  add_paragraph(&document, runs, "Yanchi county gazetteer");

  const std::string titled = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                      docv1::DOC_ITEM_LABEL_FOOTNOTE, "See");
  const std::string tail = add_hosted_group(&document, titled, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, tail, "p. ");
  add_paragraph(&document, tail, "4");
  const std::string after = add_hosted_group(&document, titled, docv1::GROUP_LABEL_UNSPECIFIED);
  add_paragraph(&document, after, "a later child");

  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string item = add_text(&document, list, docv1::BaseTextItem::kListItem,
                                    docv1::DOC_ITEM_LABEL_LIST_ITEM, "");
  const std::string item_runs = add_hosted_group(&document, item, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, item_runs, "bold ");
  add_paragraph(&document, item_runs, "lead");
  const std::string sublist = add_hosted_group(&document, item, docv1::GROUP_LABEL_LIST);
  add_text(&document, sublist, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "nested");

  require_equal(body_of(document),
                "  <footnote>① Yanchi county gazetteer</footnote>\n"
                "  <footnote>See p. 4</footnote>\n"
                "  <paragraph>a later child</paragraph>\n"
                "  <list ordered=\"false\">\n"
                "    <list-item>bold lead</list-item>\n"
                "    <list ordered=\"false\">\n"
                "      <list-item>nested</list-item>\n"
                "    </list>\n"
                "  </list>\n",
                "a host's inline runs render inside its element once, after its own text, "
                "and its other children follow it (a list item's nested list inside the list)");
}

// An inline group in the body is one flow of runs, so it folds into one
// paragraph, as the HTML and Google Docs exports fold it, instead of one
// paragraph per run.
void verify_a_body_inline_group_folds_into_one_paragraph() {
  docv1::Document document = base_document("inline.pdf");
  const std::string runs = add_group(&document, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "Water is ");
  const std::string bold = add_paragraph(&document, runs, "wet ");
  text_base_at(&document, bold)->mutable_formatting()->set_bold(true);
  add_paragraph(&document, runs, "");
  add_text(&document, runs, docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA,
           "H_2O");
  require_equal(body_of(document), "  <paragraph>Water is wet H_2O</paragraph>\n",
                "inline runs concatenate as written, formatting kept as text");
}

void verify_inline_runs_keep_their_own_spaces() {
  docv1::Document document = base_document("spaces.pdf");
  const std::string runs = add_group(&document, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "hello ");
  add_paragraph(&document, runs, "world");
  require_equal(body_of(document), "  <paragraph>hello world</paragraph>\n",
                "a trailing space on a run is the only space between runs");

  docv1::Document glued = base_document("glued.pdf");
  const std::string word = add_group(&glued, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&glued, word, "un");
  add_paragraph(&glued, word, "break");
  require_equal(body_of(glued), "  <paragraph>unbreak</paragraph>\n",
                "runs with no boundary space stay one word");
}

// A host's own text and its runs are two pieces of one flow, and docling
// joins them with one space. The runs among themselves add none.
void verify_a_host_text_is_spaced_from_its_runs() {
  docv1::Document document = base_document("host-space.pdf");
  const std::string note = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_FOOTNOTE, "See");
  const std::string runs = add_hosted_group(&document, note, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "p.");
  add_paragraph(&document, runs, "4");
  require_equal(body_of(document), "  <footnote>See p.4</footnote>\n",
                "one space after the host text, none between runs");
}

// A table's footnotes render after it, each holding its
// nested content (a field region held by an otherwise empty footnote) inside
// its own element; an empty footnote is omitted, and a footnote the tree also
// links ahead of the table still renders once, with its table.
void verify_float_footnotes_render_after_their_float_with_nested_content() {
  docv1::Document document = base_document("footnotes.pdf");
  const std::string early = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                     docv1::DOC_ITEM_LABEL_FOOTNOTE, "Plain note.");
  auto* table = add_table(&document, "#/body");
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "x", false, 0, 0);
  const std::string table_ref = table->self_ref();
  const std::string region_note =
      add_owned_text(&document, table_ref, docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  add_hosted_field_region(&document, region_note, "K:", "V");
  const std::string empty_note =
      add_owned_text(&document, table_ref, docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  // The region is also linked under the body, ahead of the table like the
  // plain footnote; both still render only with the table.
  auto* body = document.mutable_body()->mutable_children();
  body->Add()->set_ref("#/field_regions/0");
  for (int index = body->size() - 1; index > 0; --index) body->SwapElements(index, index - 1);
  auto* footnotes = document.mutable_tables(0)->mutable_footnotes();
  for (const auto& ref : {region_note, early, empty_note}) footnotes->Add()->set_ref(ref);
  add_paragraph(&document, "#/body", "after");

  const std::string expected =
      "  <table>\n"
      "    <tr>\n"
      "      <td>x</td>\n"
      "    </tr>\n"
      "  </table>\n"
      "  <footnote>\n"
      "    <paragraph>K:</paragraph>\n"
      "    <paragraph>V</paragraph>\n"
      "  </footnote>\n"
      "  <footnote>Plain note.</footnote>\n"
      "  <paragraph>after</paragraph>\n";
  require_equal(body_of(document), expected,
                "the footnotes follow their table, nested content inside, each once");
  const Archive read = unzip(render_dclx(document));
  require_equal(read.members.at("document.xml"), kRoot + expected + "</doclang>\n",
                "the archive's document.xml carries the same footnotes");
}

// The same for a figure's captions: a caption holding nested content keeps
// it inside its element (its own text first), a caption with nothing in it
// is omitted, and a picture's footnote follows the picture.
void verify_float_captions_keep_their_nested_content() {
  docv1::Document document = base_document("captions.pdf");
  auto* figure = add_picture(&document, "#/body", "figs/a.png");
  const std::string figure_ref = figure->self_ref();
  const std::string first =
      add_owned_text(&document, figure_ref, docv1::DOC_ITEM_LABEL_CAPTION, "A chart");
  const std::string sourced =
      add_owned_text(&document, figure_ref, docv1::DOC_ITEM_LABEL_CAPTION, "Source:");
  const std::string runs = add_hosted_group(&document, sourced, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "survey");
  const std::string blocks = add_hosted_group(&document, sourced, docv1::GROUP_LABEL_UNSPECIFIED);
  add_paragraph(&document, blocks, "n = 40");
  const std::string empty =
      add_owned_text(&document, figure_ref, docv1::DOC_ITEM_LABEL_CAPTION, "");
  const std::string note =
      add_owned_text(&document, figure_ref, docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  add_paragraph(&document, add_hosted_group(&document, note, docv1::GROUP_LABEL_INLINE),
                "estimated");
  auto* picture = document.mutable_pictures(0);
  for (const auto& ref : {first, sourced, empty}) picture->add_captions()->set_ref(ref);
  picture->add_footnotes()->set_ref(note);

  require_equal(body_of(document),
                "  <caption>A chart</caption>\n"
                "  <caption>\n"
                "    Source: survey\n"
                "    <paragraph>n = 40</paragraph>\n"
                "  </caption>\n"
                "  <picture uri=\"figs/a.png\"/>\n"
                "  <footnote>estimated</footnote>\n",
                "captions keep their nested content inside their element and the footnote "
                "follows the picture");
}

// Nested content is escaped wherever it lands: runs joined into a host's
// text, the text line and the nested blocks of a satellite, and the
// satellite's <href/> head.
void verify_nested_content_is_xml_escaped() {
  docv1::Document document = base_document("escaped.pdf");
  const std::string note = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  const std::string runs = add_hosted_group(&document, note, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "a < b ");
  add_paragraph(&document, runs, "& c");
  auto* table = add_table(&document, "#/body");
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "x", false, 0, 0);
  const std::string caption =
      add_owned_text(&document, table->self_ref(), docv1::DOC_ITEM_LABEL_CAPTION, "T<1>");
  text_base_at(&document, caption)->set_hyperlink("https://e.x/?a=1&b=\"2\"");
  const std::string blocks =
      add_hosted_group(&document, caption, docv1::GROUP_LABEL_UNSPECIFIED);
  add_paragraph(&document, blocks, "n & m");
  document.mutable_tables(0)->add_captions()->set_ref(caption);

  require_equal(body_of(document),
                "  <footnote>a &lt; b &amp; c</footnote>\n"
                "  <caption>\n"
                "    <href uri=\"https://e.x/?a=1&amp;b=&quot;2&quot;\"/>\n"
                "    T&lt;1&gt;\n"
                "    <paragraph>n &amp; m</paragraph>\n"
                "  </caption>\n"
                "  <table>\n"
                "    <tr>\n"
                "      <td>x</td>\n"
                "    </tr>\n"
                "  </table>\n",
                "joined runs, satellite text, nested blocks and the href are all escaped");
}

// A list keeps what is not a list item where the producer put it, one level
// in (an inline flow as one paragraph, a table), and a list inside an inline
// flow keeps its structure after the flow's text instead of folding into it.
void verify_lists_keep_their_nested_blocks() {
  docv1::Document document = base_document("list-blocks.pdf");
  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "one");
  const std::string flow = add_group(&document, list, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, flow, "run a ");
  add_paragraph(&document, flow, "run b");
  auto* table = add_table(&document, list);
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "cell", false, 0, 0);
  add_text(&document, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "two");

  const std::string lead = add_group(&document, "#/body", docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, lead, "lead");
  const std::string inner = add_group(&document, lead, docv1::GROUP_LABEL_LIST);
  add_text(&document, inner, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "first");

  require_equal(body_of(document),
                "  <list ordered=\"false\">\n"
                "    <list-item>one</list-item>\n"
                "    <paragraph>run a run b</paragraph>\n"
                "    <table>\n"
                "      <tr>\n"
                "        <td>cell</td>\n"
                "      </tr>\n"
                "    </table>\n"
                "    <list-item>two</list-item>\n"
                "  </list>\n"
                "  <paragraph>lead</paragraph>\n"
                "  <list ordered=\"false\">\n"
                "    <list-item>first</list-item>\n"
                "  </list>\n",
                "a list's other blocks render in place and a list in a flow stays a list");
}

// Inside a rich cell: a list item hosting its runs, and a nested table whose
// footnote follows it inside the cell.
void verify_a_rich_cell_keeps_hosts_and_satellites() {
  docv1::Document document = base_document("rich-nested.pdf");
  auto* table = add_table(&document, "#/body");
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  const std::string blocks =
      add_owned_group(&document, table->self_ref(), docv1::GROUP_LABEL_UNSPECIFIED);
  add_cell(table->mutable_data(), nullptr, "", false, 0, 0)->mutable_ref()->set_ref(blocks);
  const std::string list = add_group(&document, blocks, docv1::GROUP_LABEL_LIST);
  const std::string item = add_text(&document, list, docv1::BaseTextItem::kListItem,
                                    docv1::DOC_ITEM_LABEL_LIST_ITEM, "");
  const std::string runs = add_hosted_group(&document, item, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, runs, "x ");
  add_paragraph(&document, runs, "<y>");
  auto* inner = add_table(&document, blocks);
  inner->mutable_data()->set_num_rows(1);
  inner->mutable_data()->set_num_cols(1);
  add_cell(inner->mutable_data(), nullptr, "in", false, 0, 0);
  const std::string note =
      add_owned_text(&document, inner->self_ref(), docv1::DOC_ITEM_LABEL_FOOTNOTE, "inner note");
  document.mutable_tables(1)->add_footnotes()->set_ref(note);

  require_equal(body_of(document),
                "  <table>\n"
                "    <tr>\n"
                "      <td>\n"
                "        <list ordered=\"false\">\n"
                "          <list-item>x &lt;y&gt;</list-item>\n"
                "        </list>\n"
                "        <table>\n"
                "          <tr>\n"
                "            <td>in</td>\n"
                "          </tr>\n"
                "        </table>\n"
                "        <footnote>inner note</footnote>\n"
                "      </td>\n"
                "    </tr>\n"
                "  </table>\n",
                "a rich cell holds a hosting list item and a footnoted table");
}

// A float in an excluded layer never renders, so it claims no satellite: a
// footnote the producer also linked into the body still renders there.
void verify_an_excluded_float_leaves_its_satellites_to_the_body() {
  docv1::Document document = base_document("furniture.pdf");
  auto* table = add_table(&document, "#/body");
  table->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "x", false, 0, 0);
  const std::string note = add_text(&document, "#/body", docv1::BaseTextItem::kText,
                                    docv1::DOC_ITEM_LABEL_FOOTNOTE, "body note");
  document.mutable_tables(0)->add_footnotes()->set_ref(note);
  require_equal(body_of(document), "  <footnote>body note</footnote>\n",
                "the excluded table is gone and its footnote stays in the body");
}

// docling-core #1059: only the first InlineGroup nests in its host. A later
// group has no host element of its own, so this dialect wraps it as a
// sibling <paragraph> (upstream wraps it as <text>). First-group nesting is
// unchanged, and a plain child between or after the groups stays its own
// paragraph.
void verify_later_inline_groups_of_a_text_host_are_wrapped() {
  docv1::Document document = base_document("two-inline-groups.pdf");
  const std::string parent = add_paragraph(&document, "#/body", "Parent");
  const std::string first = add_hosted_group(&document, parent, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, first, "Hello ");
  add_paragraph(&document, first, "world");
  const std::string second = add_hosted_group(&document, parent, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&document, second, "Second ");
  add_paragraph(&document, second, "para");
  add_hosted_paragraph(&document, parent, "Plain child");

  require_equal(body_of(document),
                "  <paragraph>Parent Hello world</paragraph>\n"
                "  <paragraph>Second para</paragraph>\n"
                "  <paragraph>Plain child</paragraph>\n",
                "only the first inline group nests in the host; a later group and a "
                "plain child each keep their own paragraph wrap");

  docv1::Document mixed = base_document("mixed-inline-blocks.pdf");
  const std::string host = add_paragraph(&mixed, "#/body", "Host");
  const std::string lead = add_hosted_group(&mixed, host, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&mixed, lead, "one");
  add_hosted_paragraph(&mixed, host, "plain");
  const std::string later = add_hosted_group(&mixed, host, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&mixed, later, "two");
  const std::string list = add_hosted_group(&mixed, host, docv1::GROUP_LABEL_LIST);
  add_text(&mixed, list, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "item");

  require_equal(body_of(mixed),
                "  <paragraph>Host one</paragraph>\n"
                "  <paragraph>plain</paragraph>\n"
                "  <paragraph>two</paragraph>\n"
                "  <list ordered=\"false\">\n"
                "    <list-item>item</list-item>\n"
                "  </list>\n",
                "mixed inline and block children keep document order, and the later "
                "inline group stays a wrapped paragraph");

  docv1::Document note = base_document("footnote-two-inline.pdf");
  const std::string footnote = add_text(&note, "#/body", docv1::BaseTextItem::kText,
                                        docv1::DOC_ITEM_LABEL_FOOTNOTE, "See");
  const std::string note_first = add_hosted_group(&note, footnote, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&note, note_first, "p. ");
  add_paragraph(&note, note_first, "4");
  const std::string note_later = add_hosted_group(&note, footnote, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&note, note_later, "and ");
  add_paragraph(&note, note_later, "5");

  require_equal(body_of(note),
                "  <footnote>See p. 4</footnote>\n"
                "  <paragraph>and 5</paragraph>\n",
                "a footnote nests only its first inline group; the later group wraps "
                "as a paragraph, this dialect's text element");
}

// A text-less host whose first child is not a group already nests every
// child (docling-core #1059 leaves that case alone). An empty paragraph
// adds no element of its own, so the children render in its place; an empty
// footnote keeps them inside its element.
void verify_inline_group_after_plain_child_of_textless_host_stays_nested() {
  docv1::Document paragraph = base_document("textless-plain-then-inline.pdf");
  const std::string parent = add_paragraph(&paragraph, "#/body", "");
  add_hosted_paragraph(&paragraph, parent, "Plain ");
  const std::string group = add_hosted_group(&paragraph, parent, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&paragraph, group, "bold");
  require_equal(body_of(paragraph),
                "  <paragraph>Plain </paragraph>\n"
                "  <paragraph>bold</paragraph>\n",
                "a text-less paragraph still renders its plain child and later inline "
                "group as sibling paragraphs");

  docv1::Document note = base_document("textless-footnote-plain-then-inline.pdf");
  const std::string footnote = add_text(&note, "#/body", docv1::BaseTextItem::kText,
                                        docv1::DOC_ITEM_LABEL_FOOTNOTE, "");
  add_hosted_paragraph(&note, footnote, "Plain ");
  const std::string runs = add_hosted_group(&note, footnote, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&note, runs, "bold");
  require_equal(body_of(note),
                "  <footnote>\n"
                "    <paragraph>Plain </paragraph>\n"
                "    <paragraph>bold</paragraph>\n"
                "  </footnote>\n",
                "a text-less footnote whose first child is not a group still nests "
                "the later inline group, with no extra wrap of its own");
}

void verify_multi_provenance_text_leaves_document_unchanged() {
  docv1::Document document = base_document("multi-prov.pdf");
  add_page(&document, 1, 100, 200);
  add_page(&document, 2, 100, 200);
  add_paragraph(&document, "#/body", "First page. Second page.");
  auto* prov = document.mutable_texts(0)->mutable_text()->mutable_base()->mutable_prov();
  add_prov(prov, 1, 10, 20, 90, 40);
  add_prov(prov, 2, 12, 30, 88, 50);

  std::string before;
  require(document.SerializeToString(&before), "multi-prov document serializes before render");

  const std::string xml = render_doclang(document);
  require_equal(xml, kRoot + "  <paragraph>First page. Second page.</paragraph>\n</doclang>",
                "multi-prov text renders once without splitting");

  DoclangOptions with_breaks;
  with_breaks.add_page_breaks = true;
  const std::string xml_breaks = render_doclang(document, with_breaks);
  require(xml_breaks.contains("<paragraph>First page. Second page.</paragraph>") &&
              xml_breaks.contains("<page_break/>"),
          "page break tracking works without mutating or splitting multi-prov item");

  std::string after;
  require(document.SerializeToString(&after), "multi-prov document serializes after render");
  require_equal(after, before, "DocLang render leaves input Document byte-identical");
  require_equal(document.texts(0).text().base().prov_size(), 2,
                "both ProvenanceItem entries remain intact");
  require_equal(document.texts(0).text().base().prov(0).page_no(), 1, "first prov stays page 1");
  require_equal(document.texts(0).text().base().prov(1).page_no(), 2, "second prov stays page 2");
}

}  // namespace doclang_renderer_test
