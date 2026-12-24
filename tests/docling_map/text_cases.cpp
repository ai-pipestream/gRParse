// Paragraphs: what they become, where they stand and how they are formatted.

#include "cases.h"
#include "common.h"

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

void verify_paragraph_classification() {
  grparse::DoclingMapper mapper;
  mapper.consume(paragraph_event("The Title", "Title"));
  mapper.consume(paragraph_event("Heading", "Heading 2", 2));
  mapper.consume(paragraph_event("bullet", "", 0, 0));
  mapper.consume(paragraph_event("plain body", ""));
  const docv1::Document& document = mapper.document();
  require(document.texts_size() == 4, "four paragraphs map to four texts");
  require(document.texts(0).has_title() &&
              document.texts(0).title().base().label() ==
                  docv1::DOC_ITEM_LABEL_TITLE,
          "Title style maps to the title variant");
  require(document.texts(1).has_section_header() &&
              document.texts(1).section_header().level() == 2,
          "outline level maps to a section header carrying its level");
  require(document.texts(2).has_list_item(),
          "list level zero and up maps to a list item");
  require(document.texts(3).has_text() &&
              document.texts(3).text().base().text() == "plain body" &&
              document.texts(3).text().base().orig() == "plain body",
          "plain paragraph keeps text and orig");
  require(document.body().children_size() == 4 &&
              document.body().children(0).ref() == "#/texts/0",
          "every paragraph links under the body in order");
  const auto& source = document.texts(3).text().base().source();
  require(source.size() == 1 && source[0].has_collector() &&
              source[0].collector().collector() == "libreoffice" &&
              source[0].collector().model() == "lok",
          "every mapped item is stamped with the libreoffice collector");
  require(grparse::docling_integrity_errors(document).empty(),
          "paragraph mapping stays well formed");
}

void verify_line_prov_is_page_local_with_charspans() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_list_level(-1);  // wire contract: -1 means not a list item
  paragraph->set_char_offset(100);
  *paragraph->add_runs() = make_run("hello world", 100);
  // A measured line on page two: absolute y minus the 20000 page origin.
  officev1::LineBox* measured = paragraph->add_line_rects();
  measured->set_page_index(1);
  measured->set_x_twips(1000);
  measured->set_y_twips(21000);
  measured->set_width_twips(500);
  measured->set_height_twips(200);
  measured->set_char_start(0);
  measured->set_char_end(5);
  // An unmeasured line keeps the full item span.
  officev1::LineBox* unmeasured = paragraph->add_line_rects();
  unmeasured->set_page_index(1);
  unmeasured->set_x_twips(1000);
  unmeasured->set_y_twips(21200);
  unmeasured->set_width_twips(500);
  unmeasured->set_height_twips(200);
  unmeasured->set_char_start(-1);
  unmeasured->set_char_end(-1);
  mapper.consume(event);
  const auto& base = mapper.document().texts(0).text().base();
  require(base.prov_size() == 2, "one provenance item per line box");
  const docv1::ProvenanceItem& first = base.prov(0);
  require(first.page_no() == 2, "line provenance carries one-based page");
  require(first.bbox().l() == 1000.0 && first.bbox().t() == 1000.0 &&
              first.bbox().r() == 1500.0 && first.bbox().b() == 1200.0,
          "document-absolute line boxes become page-local");
  require(first.bbox().coord_origin() == docv1::COORD_ORIGIN_TOPLEFT,
          "provenance boxes are top-left origin");
  require(first.charspan().start() == 0 && first.charspan().end() == 5,
          "measured lines narrow their item-relative charspan");
  require(base.prov(1).charspan().start() == 0 &&
              base.prov(1).charspan().end() == 11,
          "unmeasured lines keep the full item span");
}

// A document-absolute box on a page whose rectangle never arrived cannot be
// reduced to page-local. The item keeps its provenance (dropping it loses
// the page number too), the numbers stay exactly as they came, and no
// coordinate origin is claimed: a consumer must not read them as
// page-local. The fold says so once per page rather than once per box.
void verify_unknown_page_rect_warns_instead_of_stamping_silently() {
  grparse::DoclingMapper mapper;
  // No DocumentInfo, so no page rectangle is known for any page.
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_list_level(-1);  // wire contract: -1 means not a list item
  paragraph->set_char_offset(0);
  *paragraph->add_runs() = make_run("unplaced");
  for (int line = 0; line < 2; ++line) {
    officev1::LineBox* box = paragraph->add_line_rects();
    box->set_page_index(2);
    box->set_x_twips(1000);
    box->set_y_twips(21000 + line * 200);
    box->set_width_twips(500);
    box->set_height_twips(200);
    box->set_char_start(-1);
    box->set_char_end(-1);
  }
  mapper.consume(event);

  const auto& base = mapper.document().texts(0).text().base();
  require(base.prov_size() == 2, "the item keeps its provenance, page number included");
  require(base.prov(0).bbox().t() == 21000.0,
          "with no page rectangle the box is left exactly as it came");
  require(!base.prov(0).bbox().has_coord_origin(),
          "no page-local origin is claimed for an unreduced box");
  require(mapper.warnings().size() == 1,
          "one warning per unresolved page, not one per box");
  require(mapper.warnings()[0].contains("page 3") &&
              mapper.warnings()[0].contains("document-absolute"),
          "the warning names the page and the coordinate space: " + mapper.warnings()[0]);

  // A second page with no rectangle is its own warning.
  officev1::StreamPagesResponse other;
  officev1::Paragraph* elsewhere = other.mutable_paragraph();
  elsewhere->set_list_level(-1);
  elsewhere->set_page_index(4);
  elsewhere->mutable_start()->set_x(10);
  elsewhere->mutable_start()->set_y(20);
  elsewhere->mutable_end()->set_x(30);
  elsewhere->mutable_end()->set_y(40);
  *elsewhere->add_runs() = make_run("also unplaced");
  mapper.consume(other);
  require(mapper.warnings().size() == 2 && mapper.warnings()[1].contains("page 5"),
          "each unresolved page warns once");
}

void verify_caret_prov_fallback_and_unresolved_page() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_list_level(-1);  // wire contract: -1 means not a list item
  paragraph->set_page_index(0);
  paragraph->mutable_start()->set_x(900);
  paragraph->mutable_start()->set_y(400);
  paragraph->mutable_end()->set_x(300);
  paragraph->mutable_end()->set_y(700);
  *paragraph->add_runs() = make_run("anchored");
  mapper.consume(event);
  const auto& base = mapper.document().texts(0).text().base();
  require(base.prov_size() == 1, "no line rects falls back to caret anchors");
  require(base.prov(0).bbox().l() == 300.0 && base.prov(0).bbox().t() == 400.0 &&
              base.prov(0).bbox().r() == 900.0 && base.prov(0).bbox().b() == 700.0,
          "caret provenance normalizes min and max corners");

  officev1::StreamPagesResponse unresolved;
  officev1::Paragraph* off_page = unresolved.mutable_paragraph();
  off_page->set_list_level(-1);  // wire contract: -1 means not a list item
  off_page->set_page_index(-1);
  *off_page->add_runs() = make_run("nowhere");
  mapper.consume(unresolved);
  require(mapper.document().texts(1).text().base().prov_size() == 0,
          "an unresolved page appends no provenance");
}

void verify_uniform_formatting_and_hyperlinks() {
  grparse::DoclingMapper mapper;
  // Two bold runs, the second split from the first only by a hyperlink
  // boundary change back to plain, both bold: formatting stays uniform.
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_list_level(-1);  // wire contract: -1 means not a list item
  officev1::TextRun bold_link = make_run("click", 0);
  bold_link.set_weight(150.0f);
  bold_link.set_hyperlink_url("https://example.test/a");
  officev1::TextRun bold_link_tail = make_run(" here", 5);
  bold_link_tail.set_weight(150.0f);
  bold_link_tail.set_hyperlink_url("https://example.test/a");
  officev1::TextRun bold_plain = make_run(" now", 10);
  bold_plain.set_weight(150.0f);
  *paragraph->add_runs() = bold_link;
  *paragraph->add_runs() = bold_link_tail;
  *paragraph->add_runs() = bold_plain;
  mapper.consume(event);
  const auto& base = mapper.document().texts(0).text().base();
  require(base.has_formatting() && base.formatting().bold() &&
              !base.formatting().italic(),
          "uniformly bold runs set item-level bold formatting");
  require(base.hyperlink() == "https://example.test/a",
          "the first hyperlink lands in the docling hyperlink slot");
  // Every link reaches the item as an inline span carrying its own range,
  // and adjacent runs agreeing on everything coalesce into one span.
  int link_spans = 0;
  for (const docv1::InlineSpan& span : base.spans()) {
    if (span.hyperlink() != "https://example.test/a") continue;
    link_spans++;
    require(span.range().start() == 0 && span.range().end() == 10,
            "the merged link span covers both runs' characters");
  }
  require(link_spans == 1,
          "adjacent runs of the same link coalesce into one span");
  require(base.meta().custom_fields().empty(),
          "links no longer need a value map");

  // Mixed formatting keeps the item's formatting unset.
  grparse::DoclingMapper mixed;
  officev1::StreamPagesResponse mixed_event;
  officev1::Paragraph* mixed_paragraph = mixed_event.mutable_paragraph();
  mixed_paragraph->set_list_level(-1);  // wire contract: -1 means not a list item
  officev1::TextRun italic = make_run("a");
  italic.set_italic(true);
  *mixed_paragraph->add_runs() = italic;
  *mixed_paragraph->add_runs() = make_run("b", 1);
  mixed.consume(mixed_event);
  require(!mixed.document().texts(0).text().base().has_formatting(),
          "mixed-format runs leave formatting unset");

  // All-plain runs also leave formatting unset (the flags carry no signal).
  grparse::DoclingMapper plain;
  plain.consume(paragraph_event("plain"));
  require(!plain.document().texts(0).text().base().has_formatting(),
          "all-default runs leave formatting unset");
}

void verify_slide_titles_after_the_first_are_section_headings() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse info_event;
  officev1::DocumentInfo* info = info_event.mutable_document_info();
  info->set_document_type("presentation");
  info->set_page_count(2);
  info->add_page_rects()->set_width_twips(14400);
  info->add_page_rects()->set_width_twips(14400);
  mapper.consume(info_event);
  for (int slide_index = 0; slide_index < 2; slide_index++) {
    officev1::StreamPagesResponse slide_event;
    slide_event.mutable_slide()->set_index(slide_index);
    mapper.consume(slide_event);
    officev1::StreamPagesResponse title_event;
    officev1::SlideShape* title = title_event.mutable_slide_shape();
    title->set_slide_index(slide_index);
    title->set_shape_type("com.sun.star.presentation.TitleTextShape");
    title->set_placeholder_role(officev1::PLACEHOLDER_ROLE_TITLE);
    *title->add_paragraphs()->add_runs() = make_run(slide_index == 0 ? "Deck" : "Agenda");
    mapper.consume(title_event);
  }
  const docv1::Document& document = mapper.document();
  require(document.texts_size() == 2, "two slide titles");
  require(document.texts(0).has_title() && document.texts(0).title().base().text() == "Deck",
          "the first slide's title is the deck title");
  require(document.texts(1).has_section_header() &&
              document.texts(1).section_header().level() == 1 &&
              document.texts(1).section_header().base().text() == "Agenda",
          "a later slide's title is a level-1 section heading");
}

}  // namespace docling_map_test
