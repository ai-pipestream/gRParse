// Where a picture goes in the reading order.

#include "cases.h"
#include "common.h"

#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

officev1::StreamPagesResponse empty_paragraph_event(int page_index, long long caret_y,
                                                    const std::string& text = "") {
  officev1::StreamPagesResponse event = paragraph_event(text);
  event.mutable_paragraph()->set_page_index(page_index);
  event.mutable_paragraph()->mutable_start()->set_y(caret_y);
  event.mutable_paragraph()->mutable_end()->set_y(caret_y);
  return event;
}

}  // namespace

void verify_inline_pictures_take_their_anchor_paragraphs_place() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(paragraph_event("Documents may contain images."));
  // The anchor paragraph: one empty run, caret at the picture's baseline,
  // below the picture's top by its height.
  mapper.consume(empty_paragraph_event(0, 14108));
  mapper.consume(paragraph_event("Alt text should communicate meaning."));
  mapper.consume(empty_paragraph_event(0, 15000, " "));  // a spacer
  mapper.consume(paragraph_event("Tables follow."));
  // Images arrive after every paragraph, as the collector emits them.
  mapper.consume(image_event(0, 0, 3929, 12398, 1958));
  mapper.consume(status_event());

  const docv1::Document& document = mapper.document();
  require(document.texts_size() == 3, "empty and whitespace paragraphs make no text items");
  for (const docv1::BaseTextItem& item : document.texts()) {
    require(!item.text().base().text().empty(), "no text item is empty");
  }
  const auto& body = document.body().children();
  require(body.size() == 4, "three paragraphs and one picture in the body");
  require(body[0].ref() == "#/texts/0" && body[1].ref() == "#/pictures/0" &&
              body[2].ref() == "#/texts/1" && body[3].ref() == "#/texts/2",
          "the picture sits where its anchor paragraph was");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.prov_size() == 1 && picture.prov(0).page_no() == 1 &&
              picture.prov(0).bbox().l() == 3929 && picture.prov(0).bbox().t() == 12398 &&
              picture.prov(0).bbox().r() == 7929 && picture.prov(0).bbox().b() == 14356,
          "the picture carries its page and box");
  require(grparse::docling_integrity_errors(document).empty(), "placement stays well formed");
}

void verify_unanchored_picture_still_trails_the_body() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(paragraph_event("Only text here."));
  mapper.consume(empty_paragraph_event(1, 21000));  // wrong page for the picture
  mapper.consume(image_event(0, 0, 100, 5000, 1000));
  mapper.consume(status_event());
  const auto& body = mapper.document().body().children();
  require(body.size() == 2 && body[1].ref() == "#/pictures/0",
          "a picture with no matching slot keeps its arrival position");
}

}  // namespace docling_map_test
