// Pages: their styles and labels, and what stands in a header or footer.

#include "cases.h"
#include "common.h"

#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

// A four-page text document, its pages stacked 20000 twips apart.
officev1::StreamPagesResponse four_page_info_event() {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_id("report.docx");
  info->set_source_format("docx");
  info->set_page_count(4);
  info->set_document_type("text");
  for (int page = 0; page < 4; page++) {
    officev1::PageRect* rect = info->add_page_rects();
    rect->set_y_twips(page * 20000);
    rect->set_width_twips(12240);
    rect->set_height_twips(15840);
  }
  return event;
}

}  // namespace

void verify_header_footer_lands_in_furniture() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::HeaderFooter* block = event.mutable_header_footer();
  block->set_footer(true);
  block->set_page_style("Default");
  officev1::Paragraph* paragraph = block->add_paragraphs();
  *paragraph->add_runs() = make_run("page 1 of 9");
  // A blank footer line is spacing and makes no item.
  block->add_paragraphs()->add_runs()->set_text("  ");
  mapper.consume(event);
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.texts_size() == 1, "each non-blank header/footer paragraph is a text");
  const auto& base = document.texts(0).text().base();
  require(base.label() == docv1::DOC_ITEM_LABEL_PAGE_FOOTER,
          "the footer flag picks the footer label");
  require(base.content_layer() == docv1::CONTENT_LAYER_FURNITURE &&
              base.parent().ref() == "#/furniture",
          "headers and footers parent under furniture");
  require(document.furniture().children_size() == 1,
          "the furniture root lists the footer text");
  require(grparse::docling_integrity_errors(document).empty(),
          "furniture mapping stays well formed");
}

// The page style each page carries lands on that page and resolves into
// the style catalogue, which streams in after the page images do.
void verify_per_page_style() {
  auto page_event = [](int index, const std::string& style) {
    officev1::StreamPagesResponse event;
    officev1::PageImage* image = event.mutable_page_image();
    image->set_index(index);
    image->set_width_px(816);
    image->set_height_px(1056);
    image->set_dpi(96);
    image->set_png("pngbytes");
    image->set_format(officev1::PAGE_IMAGE_FORMAT_PNG);
    image->set_page_style(style);
    return event;
  };
  auto style_event = [](const std::string& name) {
    officev1::StreamPagesResponse event;
    officev1::PageStyleInfo* style = event.mutable_page_style();
    style->set_name(name);
    style->set_width_twips(11906);
    style->set_height_twips(16838);
    style->set_columns(1);
    return event;
  };
  auto status_event = []() {
    officev1::StreamPagesResponse event;
    event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
    return event;
  };

  {
    // Two pages, two styles, both declared: each page names its own.
    grparse::DoclingMapper mapper;
    mapper.consume(document_info_event());
    mapper.consume(page_event(0, "First Page"));
    mapper.consume(page_event(1, "Standard"));
    mapper.consume(style_event("First Page"));
    mapper.consume(style_event("Standard"));
    mapper.consume(status_event());
    const docv1::Document& document = mapper.document();
    require(document.pages().at(1).style_name() == "First Page",
            "the first page names the style in force on it");
    require(document.pages().at(2).style_name() == "Standard",
            "the style change lands on the page it starts");
    require(mapper.warnings().empty(),
            "a resolved catalogue warns about nothing");
  }
  {
    // A page the office core named nothing for stays unnamed rather than
    // inheriting its neighbour.
    grparse::DoclingMapper mapper;
    mapper.consume(document_info_event());
    mapper.consume(page_event(0, "Standard"));
    mapper.consume(page_event(1, ""));
    mapper.consume(style_event("Standard"));
    mapper.consume(status_event());
    require(!mapper.document().pages().at(2).has_style_name(),
            "an unnamed page stays unnamed");
  }
  {
    // A name the catalogue does not declare is kept, because it is still
    // what the layout reported, and the divergence is named in a warning.
    grparse::DoclingMapper mapper;
    mapper.consume(document_info_event());
    mapper.consume(page_event(0, "Envelope"));
    mapper.consume(style_event("Standard"));
    mapper.consume(status_event());
    require(mapper.document().pages().at(1).style_name() == "Envelope",
            "an undeclared name is kept, not dropped");
    require(mapper.warnings().size() == 1 &&
                mapper.warnings()[0].contains("Envelope") &&
                mapper.warnings()[0].contains("does not declare"),
            "an undeclared name is reported once");
  }
  {
    // Without the catalogue there is nothing to resolve against, so the
    // name rides through unchecked and unremarked.
    grparse::DoclingMapper mapper;
    mapper.consume(document_info_event());
    mapper.consume(page_event(0, "Envelope"));
    mapper.consume(status_event());
    require(mapper.document().pages().at(1).style_name() == "Envelope",
            "no catalogue still keeps the name");
    require(mapper.warnings().empty(),
            "no catalogue means no divergence to report");
  }
}

// A paragraph that restarts page numbering labels its page and the pages
// after it with the numbers they print; pages before the restart print
// their ordinal, which page_no already says, and keep no label. A paragraph
// that restarts nothing (the wire's -1) labels nothing.
void verify_page_number_restart_labels_pages() {
  grparse::DoclingMapper mapper;
  mapper.consume(four_page_info_event());
  // Pages 1 and 2 (indexes 0, 1) number by ordinal; a paragraph on index 2
  // restarts numbering at 10, so the last two pages print 10 and 11.
  for (int page : {0, 2}) {
    officev1::StreamPagesResponse event = paragraph_event("page " + std::to_string(page));
    event.mutable_paragraph()->set_page_index(page);
    event.mutable_paragraph()->set_page_number_offset(page == 2 ? 10 : -1);
    mapper.consume(event);
  }
  mapper.consume(status_event());
  const auto& pages = mapper.document().pages();
  require(pages.contains(1) && !pages.at(1).has_page_label() && pages.contains(2) &&
              !pages.at(2).has_page_label(),
          "pages before the restart keep no printed label");
  require(pages.contains(3) && pages.contains(4), "the restart page and the next exist");
  require_equal(pages.at(3).page_label(), std::string("10"), "the restart page prints 10");
  require_equal(pages.at(4).page_label(), std::string("11"), "the page after it prints 11");
}

// What the worker reads about where an item lives reaches the Document: an
// image, an embedded object, a text frame and a shape anchored in a page
// header or footer are furniture, filed under #/furniture (the frame and
// the shape through their group); the same kinds anchored in the body stay
// body.
void verify_header_footer_objects_are_furniture() {
  grparse::DoclingMapper mapper;
  mapper.consume(four_page_info_event());
  for (bool header : {true, false}) {
    const std::string where = header ? "Header" : "Body";
    {
      officev1::StreamPagesResponse event;
      officev1::EmbeddedImage* image = event.mutable_embedded_image();
      image->set_name(where + "Logo");
      image->set_page_index(0);
      image->set_mime_type("image/png");
      image->set_data(where + "PNG");
      image->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::EmbeddedObject* object = event.mutable_embedded_object();
      object->set_kind(officev1::EMBEDDED_OBJECT_KIND_FORMULA);
      object->set_name(where + "Formula");
      object->set_formula(where + " formula");
      object->set_page_index(0);
      object->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::TextFrame* frame = event.mutable_text_frame();
      frame->set_name(where + "Frame");
      frame->set_page_index(0);
      frame->add_runs()->set_text(where + " frame text");
      frame->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::Shape* shape = event.mutable_shape();
      shape->set_name(where + "Shape");
      shape->set_page_index(0);
      shape->add_runs()->set_text(where + " shape text");
      shape->set_in_header_footer(header);
      mapper.consume(event);
    }
  }
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  const auto group_of = [&](const std::string& ref) -> const docv1::GroupItem* {
    for (const docv1::GroupItem& group : document.groups()) {
      if (group.self_ref() == ref) return &group;
    }
    return nullptr;
  };
  const auto text_item = [&](const std::string& text) -> const docv1::TextItemBase* {
    for (const docv1::BaseTextItem& item : document.texts()) {
      if (item.has_text() && item.text().base().text() == text) return &item.text().base();
      if (item.has_formula() && item.formula().base().orig() == text) {
        return &item.formula().base();
      }
    }
    return nullptr;
  };
  for (bool header : {true, false}) {
    const std::string where = header ? "Header" : "Body";
    const docv1::ContentLayer layer =
        header ? docv1::CONTENT_LAYER_FURNITURE : docv1::CONTENT_LAYER_BODY;
    const std::string root = header ? "#/furniture" : "#/body";
    const docv1::PictureItem* logo = nullptr;
    for (const docv1::PictureItem& picture : document.pictures()) {
      if (picture.shape().name() == where + "Logo") logo = &picture;
    }
    require(logo != nullptr && logo->content_layer() == layer && logo->parent().ref() == root,
            where + " image is filed under " + root);
    const docv1::TextItemBase* formula = text_item(where + " formula");
    require(formula != nullptr && formula->content_layer() == layer &&
                formula->parent().ref() == root,
            where + " formula is filed under " + root);
    for (const std::string& text : {where + " frame text", where + " shape text"}) {
      const docv1::TextItemBase* item = text_item(text);
      require(item != nullptr && item->content_layer() == layer, text + " has its layer");
      const docv1::GroupItem* group = group_of(item->parent().ref());
      require(group != nullptr && group->content_layer() == layer &&
                  group->parent().ref() == root,
              text + " sits in a group under " + root);
    }
  }
}

}  // namespace docling_map_test
