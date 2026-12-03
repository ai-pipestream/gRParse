// Renderer parity checks against the seven docling-core 2026-11-30
// serializer fixes (#518):
//   #933 (cb4c09d): rich headings survive export and chunk metadata
//   #1039 (16d749e): Markdown and HTML preserve code_language
//   #830 (1d55d90): Markdown indents list-item block children to content column
//   #883 (d8bcd60): Markdown hangs sub-lists without a preceding item on empty items
//   #1063 (4fc7083): HTML renders multiline table cell text with <br>
//   #884 (398b874): DocLang omits page-break sentinels when add_page_breaks is off
//   #1087 (3638cd7): XML DocLang preserves escaped RTL UTF-8 (documented no-<rtl> dialect)

#include <chrono>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/chunking/chunker.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "ai/pipestream/xml/v1/xml_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace xmlv1 = ai::pipestream::xml::v1;

namespace {

using grparse::DoclangOptions;
using grparse::render_doclang;
using grparse::render_html;
using grparse::render_markdown;
using grparse_test::add_cell;
using grparse_test::add_code;
using grparse_test::add_group;
using grparse_test::add_heading;
using grparse_test::add_owned_text;
using grparse_test::add_page;
using grparse_test::add_paragraph;
using grparse_test::add_picture;
using grparse_test::add_prov;
using grparse_test::add_table;
using grparse_test::add_text;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

docv1::TextItemBase* mutable_base(docv1::Document* doc, const std::string& ref) {
  const std::string prefix = "#/texts/";
  require(ref.starts_with(prefix), "expected text ref");
  auto* item = doc->mutable_texts(std::stoi(ref.substr(prefix.size())));
  switch (item->item_case()) {
    case docv1::BaseTextItem::kTitle:
      return item->mutable_title()->mutable_base();
    case docv1::BaseTextItem::kSectionHeader:
      return item->mutable_section_header()->mutable_base();
    case docv1::BaseTextItem::kListItem:
      return item->mutable_list_item()->mutable_base();
    case docv1::BaseTextItem::kFormula:
      return item->mutable_formula()->mutable_base();
    case docv1::BaseTextItem::kText:
      return item->mutable_text()->mutable_base();
    default:
      return nullptr;
  }
}

std::string add_child_group(docv1::Document* doc, const std::string& parent_ref,
                            docv1::GroupLabel label) {
  const std::string ref = "#/groups/" + std::to_string(doc->groups_size());
  auto* group = doc->add_groups();
  group->set_self_ref(ref);
  group->mutable_parent()->set_ref(parent_ref);
  group->set_label(label);
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  mutable_base(doc, parent_ref)->add_children()->set_ref(ref);
  return ref;
}

std::string add_child_text(docv1::Document* doc, const std::string& parent_ref,
                           docv1::BaseTextItem::ItemCase variant, docv1::DocItemLabel label,
                           const std::string& text, int level = 0, bool enumerated = false) {
  const std::string ref = "#/texts/" + std::to_string(doc->texts_size());
  auto* item = doc->add_texts();
  docv1::TextItemBase* base = nullptr;
  switch (variant) {
    case docv1::BaseTextItem::kTitle:
      base = item->mutable_title()->mutable_base();
      break;
    case docv1::BaseTextItem::kSectionHeader: {
      auto* header = item->mutable_section_header();
      header->set_level(level);
      base = header->mutable_base();
      break;
    }
    case docv1::BaseTextItem::kListItem: {
      auto* list_item = item->mutable_list_item();
      list_item->set_enumerated(enumerated);
      base = list_item->mutable_base();
      break;
    }
    case docv1::BaseTextItem::kFormula:
      base = item->mutable_formula()->mutable_base();
      break;
    default:
      base = item->mutable_text()->mutable_base();
      break;
  }
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref(parent_ref);
  base->set_label(label);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  mutable_base(doc, parent_ref)->add_children()->set_ref(ref);
  return ref;
}

std::string add_child_code(docv1::Document* doc, const std::string& parent_ref,
                           const std::string& text) {
  const std::string ref = "#/texts/" + std::to_string(doc->texts_size());
  auto* code = doc->add_texts()->mutable_code();
  code->set_self_ref(ref);
  code->mutable_parent()->set_ref(parent_ref);
  code->set_label(docv1::DOC_ITEM_LABEL_CODE);
  code->set_content_layer(docv1::CONTENT_LAYER_BODY);
  code->set_text(text);
  mutable_base(doc, parent_ref)->add_children()->set_ref(ref);
  return ref;
}

std::string add_child_list(docv1::Document* doc, const std::string& list_ref, bool ordered) {
  return add_group(doc, list_ref,
                   ordered ? docv1::GROUP_LABEL_ORDERED_LIST : docv1::GROUP_LABEL_LIST);
}

docv1::Document build_rich_heading_doc(int level, bool with_subsection) {
  docv1::Document doc = base_document("rich-heading");
  const std::string heading =
      level <= 0
          ? add_text(&doc, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "")
          : add_heading(&doc, "#/body", "", level);
  const std::string inline_ref = add_child_group(&doc, heading, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&doc, inline_ref, "Heading eq ");
  add_text(&doc, inline_ref, docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA, "y=2");
  const std::string body_parent =
      with_subsection
          ? add_child_text(&doc, heading, docv1::BaseTextItem::kSectionHeader,
                           docv1::DOC_ITEM_LABEL_SECTION_HEADER, "Subsection", 4)
          : heading;
  add_child_text(&doc, body_parent, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
                 "Body under it.");
  return doc;
}

std::size_t count_substring(const std::string& haystack, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t at = haystack.find(needle); at != std::string::npos;
       at = haystack.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

void verify_rich_headings_exports_and_chunks() {
  for (const int level : {0, 1, 3}) {
    for (const bool with_sub : {false, true}) {
      const docv1::Document doc = build_rich_heading_doc(level, with_sub);
      const int depth = level <= 0 ? 1 : level + 1;
      const std::string expected_prefix(static_cast<std::size_t>(depth), '#');

      const std::string md = render_markdown(doc);
      const std::string first_line = md.substr(0, md.find('\n'));
      require_equal(first_line, expected_prefix + " Heading eq $y=2$",
                    "Markdown keeps leading inline group in rich heading line");
      require_equal(count_substring(md, "Heading eq"), std::size_t{1},
                    "Markdown emits rich heading inline group once");
      require(md.find("Body under it.") > md.find("$y=2$"),
              "Markdown emits body after rich heading");

      const std::string html = render_html(doc);
      const std::string open = "<h" + std::to_string(depth) + ">";
      const std::string close = "</h" + std::to_string(depth) + ">";
      const std::size_t start = html.find(open);
      const std::size_t end = html.find(close, start);
      require(start != std::string::npos && end != std::string::npos,
              "HTML emits rich heading tag " + open);
      const std::string heading_html = html.substr(start + open.size(), end - start - open.size());
      require(heading_html.contains("Heading eq") && heading_html.contains("y=2") &&
                  !heading_html.contains("Body under it."),
              "HTML places inline content inside heading and body after: " + heading_html);
      require_equal(count_substring(html, "Heading eq"), std::size_t{1},
                    "HTML emits rich heading inline group once");
      require(html.find("Body under it.") > end, "HTML emits body after closing heading tag");

      const std::string doclang = render_doclang(doc);
      require_equal(count_substring(doclang, "Heading eq y=2"), std::size_t{1},
                    "DocLang emits rich heading inline group once");
      require(doclang.find("Heading eq y=2") < doclang.find("Body under it."),
              "DocLang emits rich heading before body");

      const auto chunks = grparse::chunking::chunk_hierarchical(doc, {}, {}, "rich.pdf");
      require_equal(chunks.size(), std::size_t{1}, "rich heading does not emit its own chunk");
      require_equal(chunks[0].text(), std::string("Body under it."), "body chunks under heading");
      std::vector<std::string> expected_headings{"Heading eq $y=2$"};
      if (with_sub) expected_headings.emplace_back("Subsection");
      const std::vector<std::string> actual_headings(chunks[0].headings().begin(),
                                                     chunks[0].headings().end());
      require(actual_headings == expected_headings,
              "hierarchical chunk headings preserve rich heading");

      parsev1::HybridChunkerOptions hybrid;
      hybrid.set_max_tokens(100);
      std::vector<parsev1::Chunk> hchunks;
      require(grparse::chunking::chunk_hybrid(doc, {}, hybrid, "rich.pdf", &hchunks).ok(),
              "hybrid chunking succeeds");
      require_equal(hchunks.size(), std::size_t{1}, "one hybrid chunk");
      require_equal(hchunks[0].headings(0), std::string("Heading eq $y=2$"),
                    "hybrid chunk preserves rich heading context");
    }
  }

  // Multiline inline run inside a rich heading collapses hard line breaks to one line.
  for (const int level : {0, 1}) {
    docv1::Document ml = base_document("multiline-rich-heading");
    const std::string heading =
        level == 0
            ? add_text(&ml, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "")
            : add_heading(&ml, "#/body", "", 1);
    const std::string inline_ref = add_child_group(&ml, heading, docv1::GROUP_LABEL_INLINE);
    add_paragraph(&ml, inline_ref, "Line1\nLine2 ");
    add_text(&ml, inline_ref, docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA, "y=2");
    add_child_text(&ml, heading, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT, "Body.");
    const std::string hashes = level == 0 ? "#" : "##";
    require_equal(render_markdown(ml), hashes + " Line1 Line2 $y=2$\n\nBody.",
                  "multiline inline run stays on a single Markdown heading line");
  }

  // Inline group following a body item under an empty heading is body, not heading text.
  for (const int level : {0, 1}) {
    docv1::Document doc = base_document("body-inline");
    const std::string heading =
        level == 0
            ? add_text(&doc, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "")
            : add_heading(&doc, "#/body", "", 1);
    add_child_text(&doc, heading, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
                   "First body.");
    const std::string body_inline = add_child_group(&doc, heading, docv1::GROUP_LABEL_INLINE);
    add_paragraph(&doc, body_inline, "Later body.");
    const int depth = level == 0 ? 1 : 2;
    const std::string md = render_markdown(doc);
    require_equal(md.substr(0, md.find('\n')), std::string(static_cast<std::size_t>(depth), '#') + " ",
                  "non-leading inline group does not fill empty Markdown heading");
    require(md.find("First body.") < md.find("Later body."),
            "body items remain in order");
    const std::string tag = "h" + std::to_string(depth);
    require(render_html(doc).contains("<" + tag + "></" + tag + ">"),
            "non-leading inline group leaves HTML heading tag empty");
  }

  // Only the leading inline group of a rich heading is its chunk title; a second inline
  // group under the heading chunks as body text under that heading trail.
  {
    docv1::Document doc = base_document("two-inline");
    const std::string heading = add_heading(&doc, "#/body", "", 1);
    const std::string title_group = add_child_group(&doc, heading, docv1::GROUP_LABEL_INLINE);
    add_paragraph(&doc, title_group, "Energy ");
    add_text(&doc, title_group, docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA,
             "E=mc^2");
    const std::string body_group = add_child_group(&doc, heading, docv1::GROUP_LABEL_INLINE);
    add_paragraph(&doc, body_group, "Second ");
    add_paragraph(&doc, body_group, "group");
    require_equal(render_markdown(doc), std::string("## Energy $E=mc^2$\n\nSecond group"),
                  "second inline group exports as body after rich heading");
    const auto chunks = grparse::chunking::chunk_hierarchical(doc, {}, {}, "two.pdf");
    require_equal(chunks.size(), std::size_t{1}, "second inline group forms one body chunk");
    require_equal(chunks[0].text(), std::string("Second group"), "second inline group text");
    require_equal(chunks[0].headings(0), std::string("Energy $E=mc^2$"),
                  "chunk trail carries only leading inline group");
  }
}

void verify_code_language_preserved_in_markdown_and_html() {
  const struct {
    docv1::CodeLanguageLabel lang;
    std::string expected_fence;
    std::string expected_html;
  } cases[] = {
      {docv1::CODE_LANGUAGE_LABEL_PYTHON, "```python\nx = 1\n```",
       "<pre><code class=\"language-python\">x = 1</code></pre>"},
      {docv1::CODE_LANGUAGE_LABEL_C_PLUS_PLUS, "```c++\nx = 1\n```",
       "<pre><code class=\"language-c++\">x = 1</code></pre>"},
      {docv1::CODE_LANGUAGE_LABEL_C_SHARP, "```c#\nx = 1\n```",
       "<pre><code class=\"language-c#\">x = 1</code></pre>"},
      {docv1::CODE_LANGUAGE_LABEL_UNKNOWN, "```\nx = 1\n```", "<pre><code>x = 1</code></pre>"},
      {docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED, "```\nx = 1\n```", "<pre><code>x = 1</code></pre>"},
  };
  for (const auto& entry : cases) {
    docv1::Document doc = base_document("code.md");
    add_code(&doc, "#/body", "x = 1", entry.lang);
    require_equal(render_markdown(doc), entry.expected_fence,
                  "Markdown fence keeps code language");
    require(render_html(doc).contains(entry.expected_html),
            "HTML block code keeps class language-*");
  }

  // Inline code never carries a fence language or class attribute.
  docv1::Document inl = base_document("inline-code.md");
  const std::string group = add_group(&inl, "#/body", docv1::GROUP_LABEL_INLINE);
  add_code(&inl, group, "x = 1", docv1::CODE_LANGUAGE_LABEL_PYTHON);
  require_equal(render_markdown(inl), std::string("`x = 1`"), "inline Markdown stays code span");
  require(render_html(inl).contains("<p><code>x = 1</code></p>"),
          "inline HTML code has no language class");
}

void verify_markdown_list_item_continuation_blocks() {
  // Mixed inline groups, nested lists, and code blocks inside list items.
  docv1::Document doc = base_document("inline_groups_in_list_items");
  const std::string group = add_group(&doc, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string item =
      add_text(&doc, group, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "");
  const std::string lead = add_child_group(&doc, item, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&doc, lead, "Intro with ");
  const std::string link = add_paragraph(&doc, lead, "a link");
  mutable_base(&doc, link)->set_hyperlink("https://example.org");
  {
    const std::string nested_ref = "#/groups/" + std::to_string(doc.groups_size());
    auto* nested = doc.add_groups();
    nested->set_self_ref(nested_ref);
    nested->set_label(docv1::GROUP_LABEL_LIST);
    nested->mutable_parent()->set_ref(item);
    nested->set_content_layer(docv1::CONTENT_LAYER_BODY);
    mutable_base(&doc, item)->add_children()->set_ref(nested_ref);
    add_text(&doc, nested_ref, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "nested");
  }
  const std::string after = add_child_group(&doc, item, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&doc, after, "After the list, see ");
  const std::string docs = add_paragraph(&doc, after, "the docs");
  mutable_base(&doc, docs)->set_hyperlink("https://example.org");

  const std::string plain = add_text(&doc, group, docv1::BaseTextItem::kListItem,
                                     docv1::DOC_ITEM_LABEL_LIST_ITEM, "Plain item");
  const std::string para = add_child_group(&doc, plain, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&doc, para, "Second paragraph, see ");
  const std::string docs2 = add_paragraph(&doc, para, "the docs");
  mutable_base(&doc, docs2)->set_hyperlink("https://example.org");

  const std::string rich =
      add_text(&doc, group, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "");
  const std::string rich_text = add_child_group(&doc, rich, docv1::GROUP_LABEL_INLINE);
  const std::string bold = add_paragraph(&doc, rich_text, "Bold");
  mutable_base(&doc, bold)->mutable_formatting()->set_bold(true);
  add_paragraph(&doc, rich_text, " item text");
  add_child_code(&doc, rich, "run command");

  const std::string expected =
      "- Intro with [a link](https://example.org/)\n\n"
      "  - nested\n\n"
      "  After the list, see [the docs](https://example.org/)\n\n"
      "- Plain item\n\n"
      "  Second paragraph, see [the docs](https://example.org/)\n\n"
      "- **Bold** item text\n\n"
      "  ```\n"
      "  run command\n"
      "  ```";
  require_equal(render_markdown(doc), expected,
                "Markdown indents list item continuation blocks to content column");

  // Empty-text list item with a continuation block keeps `- \n  Only a block`.
  docv1::Document empty_item = base_document("empty-item");
  const std::string eg = add_group(&empty_item, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string ei =
      add_text(&empty_item, eg, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "");
  add_child_text(&empty_item, ei, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
                 "Only a block");
  require_equal(render_markdown(empty_item), std::string("- \n  Only a block"),
                "empty list item with continuation paragraph keeps block attached");

  // Nested list item with multiline break indents every line of the nested item.
  docv1::Document nl = base_document("nested-linebreak");
  const std::string outer = add_group(&nl, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string oitem =
      add_text(&nl, outer, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
               "Outer");
  const std::string inner = add_child_group(&nl, oitem, docv1::GROUP_LABEL_LIST);
  add_text(&nl, inner, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "line1\nline2");
  require_equal(render_markdown(nl), std::string("- Outer\n    - line1  \n    line2"),
                "nested list item with line break indents continuation line");

  // Table and picture continuation blocks under a list item align with 10. style marker width too.
  docv1::Document numbered = base_document("numbered-cont");
  const std::string ng = add_group(&numbered, "#/body", docv1::GROUP_LABEL_ORDERED_LIST);
  const std::string ni = add_text(&numbered, ng, docv1::BaseTextItem::kListItem,
                                  docv1::DOC_ITEM_LABEL_LIST_ITEM, "Item", 0, true);
  numbered.mutable_texts(std::stoi(ni.substr(8)))->mutable_list_item()->set_marker("10.");
  add_child_text(&numbered, ni, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
                 "Aligned to 4 spaces");
  require_equal(render_markdown(numbered), std::string("10. Item\n\n    Aligned to 4 spaces"),
                "continuation block indents to marker width + 1");
}

void verify_markdown_orphan_sublists() {
  // List starting with unordered sub-list.
  {
    docv1::Document doc = base_document("orphan");
    const std::string outer = add_group(&doc, "#/body", docv1::GROUP_LABEL_LIST);
    const std::string inner = add_child_list(&doc, outer, false);
    add_text(&doc, inner, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "inner a");
    add_text(&doc, inner, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "inner b");
    add_text(&doc, outer, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "outer two");
    require_equal(render_markdown(doc),
                  std::string("-   - inner a\n    - inner b\n- outer two"),
                  "list starting with sub-list hangs on empty item");
  }

  // List starting with enumerated sub-list.
  {
    docv1::Document doc = base_document("orphan-enum");
    const std::string outer = add_group(&doc, "#/body", docv1::GROUP_LABEL_LIST);
    const std::string inner = add_child_list(&doc, outer, true);
    for (const char* label : {"inner a", "inner b"}) {
      const std::string ref = add_text(&doc, inner, docv1::BaseTextItem::kListItem,
                                       docv1::DOC_ITEM_LABEL_LIST_ITEM, label, 0, true);
      doc.mutable_texts(std::stoi(ref.substr(8)))->mutable_list_item()->set_marker("");
    }
    add_text(&doc, outer, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "outer two");
    require_equal(render_markdown(doc),
                  std::string("-   1. inner a\n    2. inner b\n- outer two"),
                  "list starting with enumerated sub-list preserves numbering");
  }

  // Nested orphan sub-list (enumerated outer) does not create a setext heading under parent item.
  {
    docv1::Document doc = base_document("nested-orphan");
    const std::string o = add_group(&doc, "#/body", docv1::GROUP_LABEL_ORDERED_LIST);
    const std::string one = add_text(&doc, o, docv1::BaseTextItem::kListItem,
                                     docv1::DOC_ITEM_LABEL_LIST_ITEM, "one", 0, true);
    doc.mutable_texts(std::stoi(one.substr(8)))->mutable_list_item()->set_marker("");
    const std::string i = add_child_list(&doc, o, false);
    const std::string k = add_child_list(&doc, i, true);
    for (const char* label : {"deep", "deep two"}) {
      const std::string ref = add_text(&doc, k, docv1::BaseTextItem::kListItem,
                                       docv1::DOC_ITEM_LABEL_LIST_ITEM, label, 0, true);
      doc.mutable_texts(std::stoi(ref.substr(8)))->mutable_list_item()->set_marker("");
    }
    add_text(&doc, i, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "mid");
    require_equal(render_markdown(doc),
                  std::string("1. one\n    -   1. deep\n        2. deep two\n    - mid"),
                  "nested orphan sub-list keeps item marker on first sub-list line");
  }

  // Orphan sub-list when preceding enumerated item is excluded (e.g. non-body layer) keeps its index.
  {
    docv1::Document doc = base_document("orphan-pos");
    const std::string outer = add_group(&doc, "#/body", docv1::GROUP_LABEL_ORDERED_LIST);
    const std::string hidden = add_text(&doc, outer, docv1::BaseTextItem::kListItem,
                                        docv1::DOC_ITEM_LABEL_LIST_ITEM, "outer one", 0, true);
    mutable_base(&doc, hidden)->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
    doc.mutable_texts(std::stoi(hidden.substr(8)))->mutable_list_item()->set_marker("");
    const std::string inner = add_child_list(&doc, outer, false);
    add_text(&doc, inner, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             "inner b");
    const std::string last = add_text(&doc, outer, docv1::BaseTextItem::kListItem,
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, "outer two", 0, true);
    doc.mutable_texts(std::stoi(last.substr(8)))->mutable_list_item()->set_marker("");
    require_equal(render_markdown(doc), std::string("2.  - inner b\n3. outer two"),
                  "orphan sub-list in enumerated list takes its positional index");
  }

  // Plain text with leading whitespace in a list group does not receive an empty marker.
  {
    docv1::Document doc = base_document("lead-space");
    const std::string group = add_group(&doc, "#/body", docv1::GROUP_LABEL_LIST);
    add_paragraph(&doc, group, " lead");
    add_text(&doc, group, docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "item");
    require_equal(render_markdown(doc), std::string(" lead\n- item"),
                  "leading-space paragraph in list gets no orphan marker");
  }
}

void verify_html_multiline_table_cells() {
  const struct {
    std::string text;
    bool header;
    std::string expected;
  } cases[] = {
      {"Expedited\nOvernight", false, "<td>Expedited<br>Overnight</td>"},
      {"Header one\nHeader two", true, "<th>Header one<br>Header two</th>"},
      {"a & b\n<c>", false, "<td>a &amp; b<br>&lt;c&gt;</td>"},
      {"  trimmed\nline  ", false, "<td>trimmed<br>line</td>"},
  };
  for (const auto& entry : cases) {
    docv1::Document doc = base_document("cell-br");
    auto* table = add_table(&doc, "#/body");
    auto* data = table->mutable_data();
    data->set_num_rows(1);
    data->set_num_cols(1);
    add_cell(data, nullptr, entry.text, entry.header, 0, 0);
    require(render_html(doc).contains(entry.expected),
            "HTML renders multiline table cell with <br>: " + entry.expected);
  }
}

void verify_doclang_page_break_and_rtl_dialect() {
  // #884: cross-page list, multi-prov paragraph, and multi-prov table with add_page_breaks off.
  docv1::Document cross = base_document("cross-page");
  add_page(&cross, 1, 100, 100);
  add_page(&cross, 2, 100, 100);
  const std::string list = add_group(&cross, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string i1 = add_text(&cross, list, docv1::BaseTextItem::kListItem,
                                  docv1::DOC_ITEM_LABEL_LIST_ITEM, "p1");
  add_prov(mutable_base(&cross, i1)->mutable_prov(), 1, 0, 0, 10, 10);
  const std::string i2 = add_text(&cross, list, docv1::BaseTextItem::kListItem,
                                  docv1::DOC_ITEM_LABEL_LIST_ITEM, "p2");
  add_prov(mutable_base(&cross, i2)->mutable_prov(), 2, 0, 0, 10, 10);
  const std::string mp = add_paragraph(&cross, "#/body", "multi para");
  add_prov(mutable_base(&cross, mp)->mutable_prov(), 1, 0, 0, 10, 10);
  add_prov(mutable_base(&cross, mp)->mutable_prov(), 2, 0, 0, 10, 10);
  auto* table = add_table(&cross, "#/body");
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "c", false, 0, 0);
  add_prov(table->mutable_prov(), 1, 0, 0, 10, 10);
  add_prov(table->mutable_prov(), 2, 0, 0, 10, 10);

  const std::string without_breaks = render_doclang(cross);
  require(!without_breaks.contains("<page_break/>") &&
              !without_breaks.contains("DOCLING_DOC_PAGE_BREAK"),
          "render_doclang with add_page_breaks=false omits page breaks and sentinels");
  require_equal(count_substring(without_breaks, "<list "), std::size_t{1},
                "page-spanning list stays a single <list> block");
  DoclangOptions with_breaks;
  with_breaks.add_page_breaks = true;
  require(render_doclang(cross, with_breaks).contains("<page_break/>"),
          "add_page_breaks=true still emits page_break when requested");

  // #1087 documented deviation: gRParse XML DocLang dialect escapes RTL text and keeps exact
  // UTF-8 characters without adding <rtl> or CDATA wrappers.
  docv1::Document rtl = base_document("rtl-escaped");
  add_paragraph(&rtl, "#/body", "قال \"مرحبا\" & وداعا");
  add_paragraph(&rtl, "#/body", "مرحبا ");
  auto* pic = add_picture(&rtl, "#/body", "");
  pic->add_captions()->set_ref(
      add_owned_text(&rtl, pic->self_ref(), docv1::DOC_ITEM_LABEL_CAPTION, "الشكل & صورة"));
  pic->add_footnotes()->set_ref(
      add_owned_text(&rtl, pic->self_ref(), docv1::DOC_ITEM_LABEL_FOOTNOTE, "حاشية"));
  auto* rtl_table = add_table(&rtl, "#/body");
  rtl_table->mutable_data()->set_num_rows(1);
  rtl_table->mutable_data()->set_num_cols(1);
  add_cell(rtl_table->mutable_data(), nullptr, "خلية", false, 0, 0);

  const std::string doclang_rtl = render_doclang(rtl);
  require(!doclang_rtl.contains("<rtl>") && !doclang_rtl.contains("<![CDATA["),
          "XML DocLang dialect keeps no <rtl> or CDATA wrappers");
  require(doclang_rtl.contains("<paragraph>قال \"مرحبا\" &amp; وداعا</paragraph>") &&
              doclang_rtl.contains("<paragraph>مرحبا </paragraph>") &&
              doclang_rtl.contains("<caption>الشكل &amp; صورة</caption>") &&
              doclang_rtl.contains("<footnote>حاشية</footnote>") &&
              doclang_rtl.contains("<td>خلية</td>"),
          "RTL escaped text, trailing whitespace, captions, footnotes, and table cells survive:\n" +
              doclang_rtl);
}

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

struct BoundService {
  std::unique_ptr<grpc::Server> server;
  int port = 0;
  explicit BoundService(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to start service");
  }
  ~BoundService() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

class FakeParityXmlService final : public xmlv1::XmlParseService::Service {
 public:
  docv1::Document doc;
  grpc::Status ParseXml(
      grpc::ServerContext* /*ctx*/,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream) override {
    xmlv1::ParseXmlRequest req;
    while (stream->Read(&req)) {
    }
    xmlv1::ParseXmlResponse doc_ev;
    *doc_ev.mutable_document() = doc;
    stream->Write(doc_ev);
    xmlv1::ParseXmlResponse status_ev;
    status_ev.mutable_status()->set_dialect(xmlv1::XML_DIALECT_DOCLANG);
    stream->Write(status_ev);
    return grpc::Status::OK;
  }
};

void verify_grpc_export_and_chunk_round_trip() {
  docv1::Document doc = base_document("grpc-518");
  add_page(&doc, 1, 100, 100);
  add_page(&doc, 2, 100, 100);
  const std::string h1 = add_heading(&doc, "#/body", "", 1);
  const std::string inline_h = add_child_group(&doc, h1, docv1::GROUP_LABEL_INLINE);
  add_paragraph(&doc, inline_h, "Heading eq ");
  add_text(&doc, inline_h, docv1::BaseTextItem::kFormula, docv1::DOC_ITEM_LABEL_FORMULA, "y=2");
  add_child_text(&doc, h1, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
                 "Body under it.");
  add_code(&doc, "#/body", "print(1)", docv1::CODE_LANGUAGE_LABEL_PYTHON);
  auto* table = add_table(&doc, "#/body");
  table->mutable_data()->set_num_rows(1);
  table->mutable_data()->set_num_cols(1);
  add_cell(table->mutable_data(), nullptr, "A\nB", false, 0, 0);

  FakeParityXmlService fake_xml;
  fake_xml.doc = doc;
  BoundService xml_server(&fake_xml);

  grparse::CollectorTargets targets;
  targets.xml = xml_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  const std::string seed = grparse::render_dclx(base_document("seed.pdf"));
  {
    parsev1::ConvertSourceRequest req;
    auto* file = req.mutable_request()->add_sources()->mutable_file();
    file->set_filename("parity.dclx");
    file->set_base64_string(grparse::encode_base64(seed.data(), seed.size()));
    auto* opts = req.mutable_request()->mutable_options();
    opts->add_from_formats(parsev1::INPUT_FORMAT_DCLX);
    opts->add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
    opts->add_to_formats(parsev1::OUTPUT_FORMAT_HTML);
    opts->add_to_formats(parsev1::OUTPUT_FORMAT_DOCLANG);

    parsev1::ConvertSourceResponse resp;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
    const grpc::Status st = stub->ConvertSource(&ctx, req, &resp);
    require(st.ok(), "ConvertSource succeeds: " + st.error_message());
    const auto& exports = resp.response().document().exports();
    require(exports.md().contains("## Heading eq $y=2$") &&
                exports.md().contains("```python\nprint(1)\n```"),
            "gRPC Markdown export keeps rich heading and code language");
    require(exports.html().contains("<h2>Heading eq <code>y=2</code></h2>") &&
                exports.html().contains("<pre><code class=\"language-python\">") &&
                exports.html().contains("<td>A<br>B</td>"),
            "gRPC HTML export keeps rich heading, code language, and <br> cell");
    require(!exports.doclang().contains("DOCLING_DOC_PAGE_BREAK") &&
                !exports.doclang().contains("<page_break/>"),
            "gRPC DocLang export omits page breaks by default");
  }
  {
    parsev1::ChunkHierarchicalSourceRequest req;
    auto* file = req.mutable_request()->add_sources()->mutable_file();
    file->set_filename("parity.dclx");
    file->set_base64_string(grparse::encode_base64(seed.data(), seed.size()));
    req.mutable_request()->mutable_convert_options()->add_from_formats(
        parsev1::INPUT_FORMAT_DCLX);

    parsev1::ChunkHierarchicalSourceResponse resp;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
    const grpc::Status st = stub->ChunkHierarchicalSource(&ctx, req, &resp);
    require(st.ok(), "ChunkHierarchicalSource succeeds: " + st.error_message());
    require(resp.response().chunks_size() >= 1 &&
                resp.response().chunks(0).headings_size() == 1 &&
                resp.response().chunks(0).headings(0) == "Heading eq $y=2$",
            "gRPC ChunkHierarchicalSource preserves rich heading metadata");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("renderer-parity-518-test", "ok", {
      verify_rich_headings_exports_and_chunks,
      verify_code_language_preserved_in_markdown_and_html,
      verify_markdown_list_item_continuation_blocks,
      verify_markdown_orphan_sublists,
      verify_html_multiline_table_cells,
      verify_doclang_page_break_and_rtl_dialect,
      verify_grpc_export_and_chunk_round_trip,
  });
}
