// The tree edits a pass makes on a finished Document (document_tree_edit.h):
// reaching a node's children and parent by reference, swapping a child, and
// taking text items out with every reference to them and to the items after
// them kept right.

#include <set>
#include <string>

#include "document_tree_edit.h"
#include "grparse/document_merge.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/document_outline.h"

namespace {

using grparse_test::add_group;
using grparse_test::add_heading;
using grparse_test::add_owned_text;
using grparse_test::add_paragraph;
using grparse_test::add_table;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;

void verify_nodes_are_reached_by_reference() {
  docv1::Document document = grparse_test::base_document("doc.pdf");
  const std::string list = add_group(&document, "#/body", docv1::GROUP_LABEL_LIST);
  const std::string item = add_paragraph(&document, list, "one");
  add_table(&document, "#/body");

  require(grparse::children_of(&document, "#/body") == document.mutable_body()->mutable_children(),
          "the body's children");
  require(grparse::children_of(&document, list) == document.mutable_groups(0)->mutable_children(),
          "a group's children");
  require(grparse::children_of(&document, "#/tables/0") ==
              document.mutable_tables(0)->mutable_children(),
          "a table's children");
  require(grparse::children_of(&document, "#/texts/7") == nullptr, "no such text");
  require(grparse::children_of(&document, "#/nowhere/0") == nullptr, "no such arena");
  require(grparse::children_of(&document, "#/texts/x") == nullptr, "no number");

  require_equal(grparse::parent_of(&document, item)->ref(), list, "an item's parent link");
  require(grparse::parent_of(&document, "#/body") == nullptr, "a root has no parent");

  auto* children = grparse::children_of(&document, list);
  require(grparse::replace_child(children, item, "#/tables/0"), "the child is found");
  require_equal(children->Get(0).ref(), "#/tables/0", "and swapped");
  require(!grparse::replace_child(children, item, "#/tables/0"), "a child not listed is not");
}

// A paragraph listed under another text item.
void add_inner(docv1::Document* document, const std::string& outer, const std::string& text) {
  const std::string ref = add_owned_text(document, outer, docv1::DOC_ITEM_LABEL_TEXT, text);
  grparse::children_of(document, outer)->Add()->set_ref(ref);
}

void verify_removed_text_leaves_no_reference_behind() {
  docv1::Document document = grparse_test::base_document("doc.pdf");
  add_heading(&document, "#/body", "Heading", 1);                     // texts 0
  const std::string outer = add_paragraph(&document, "#/body", "Outer");  // texts 1
  add_inner(&document, outer, "Inner one");                           // texts 2
  add_inner(&document, outer, "Inner two");                           // texts 3
  docv1::TableItem* table = add_table(&document, "#/body");
  const std::string caption =
      add_owned_text(&document, "#/tables/0", docv1::DOC_ITEM_LABEL_CAPTION, "Caption");  // 4
  table->add_captions()->set_ref(caption);
  const std::string note =
      add_owned_text(&document, "#/tables/0", docv1::DOC_ITEM_LABEL_FOOTNOTE, "Note");  // 5
  document.mutable_tables(0)->add_footnotes()->set_ref(note);
  add_paragraph(&document, "#/body", "Last");                         // texts 6

  grparse::ReferenceRenameLog log;
  grparse::remove_text_items(&document, {outer, caption, "#/texts/40", "#/pictures/0"});

  require_equal(outline(document),
                "section_header \"Heading\"\n"
                "text \"Inner one\"\n"
                "text \"Inner two\"\n"
                "table\n"
                "text \"Last\"\n",
                "the removed paragraph's children stand where it stood");
  require_equal(document.texts_size(), 5, "two items left the arena");
  require_equal(document.body().children(1).ref(), "#/texts/1", "the items after move up");
  require_equal(document.texts(1).text().base().parent().ref(), "#/body",
                "a child of a removed item hangs under its parent");
  require_equal(document.tables(0).captions_size(), 0, "the caption list drops the removed one");
  require_equal(document.tables(0).footnotes(0).ref(), "#/texts/3",
                "a reference to a later item follows it");
  require_equal(document.texts(3).text().base().self_ref(), "#/texts/3", "as does its own");
  require_equal(log.renames().at("#/texts/6"), "#/texts/4", "an open rename log hears of it");
  require(!log.renames().contains("#/texts/0"), "an item that kept its place is not renamed");
}

void verify_nothing_to_remove_changes_nothing() {
  docv1::Document document = grparse_test::base_document("doc.pdf");
  add_paragraph(&document, "#/body", "Only");
  const std::string before = document.SerializeAsString();
  grparse::remove_text_items(&document, {});
  grparse::remove_text_items(&document, {"#/texts/9", "#/tables/0"});
  require(document.SerializeAsString() == before, "no text item named, no change");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "document-tree-edit-test", "children, parents and removed text items hold",
      {verify_nodes_are_reached_by_reference, verify_removed_text_leaves_no_reference_behind,
       verify_nothing_to_remove_changes_nothing});
}
