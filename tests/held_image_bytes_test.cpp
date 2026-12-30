// The guard that sets a Document's image bytes aside while a chunker reads
// it (src/chunking/held_image_bytes.h): every image the contract can hold is
// reached, the Document serializes without the bytes while the guard lives,
// and it is the Document it was, byte for byte, once the guard is gone.

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "../src/chunking/held_image_bytes.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "support/check.h"

namespace {

namespace docv1 = ai::pipestream::document::v1;

using grparse::chunking::HeldImageBytes;
using grparse_test::require;
using grparse_test::require_equal;

bool same(const docv1::Document& left, const docv1::Document& right) {
  return google::protobuf::util::MessageDifferencer::Equals(left, right);
}

void fill(docv1::ImageRef* image, std::size_t bytes) {
  image->set_mimetype("image/png");
  image->set_uri("images/one.png");
  image->set_data(std::string(bytes, 'p'));
}

// One image on each kind of item that has one, and on two pages.
docv1::Document document_with_images() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* text = document.add_texts()->mutable_text()->mutable_base();
  text->set_self_ref("#/texts/0");
  text->set_text("The figure shows the quarter.");
  fill((*document.mutable_pages())[1].mutable_image(), 1000);
  fill((*document.mutable_pages())[2].mutable_image(), 2000);
  fill(document.add_pictures()->mutable_image(), 300);
  fill(document.add_tables()->mutable_image(), 40);
  fill(document.add_key_value_items()->mutable_image(), 5);
  fill(document.add_form_items()->mutable_image(), 6);
  return document;
}

void verify_every_image_is_set_aside_and_comes_back() {
  docv1::Document document = document_with_images();
  const docv1::Document before = document;
  {
    const HeldImageBytes held(&document);
    require_equal(held.images(), std::size_t{6}, "every image with bytes is held");
    require_equal(held.bytes(), std::size_t{3351}, "and all their bytes");
    const std::string without = document.SerializeAsString();
    require(without.size() + 3351 <= before.ByteSizeLong(),
            "the Document serializes without the bytes while they are held");
    require(without.find("ppppp") == std::string::npos, "and no run of them is left in it");
    require(document.pages().at(2).image().uri() == "images/one.png" &&
                !document.pages().at(2).image().has_data(),
            "an image keeps everything but its bytes");
    require(document.texts(0).text().base().text() == "The figure shows the quarter.",
            "and the text is untouched");
  }
  require(same(document, before), "the Document is the one it was once the guard is gone");
}

void verify_an_image_without_bytes_stays_as_it_was() {
  docv1::Document document;
  document.add_pictures()->mutable_image()->set_uri("https://example.test/a.png");
  document.add_pictures()->mutable_image()->set_data("");
  const docv1::Document before = document;
  {
    const HeldImageBytes held(&document);
    require_equal(held.bytes(), std::size_t{0}, "there are no bytes to hold");
  }
  require(same(document, before), "a reference and an empty image come back");
  require(!document.pictures(0).image().has_data() && document.pictures(1).image().has_data(),
          "with the presence of the field as it was");
}

void verify_the_bytes_come_back_when_the_scope_is_left_by_a_throw() {
  docv1::Document document = document_with_images();
  const docv1::Document before = document;
  try {
    const HeldImageBytes held(&document);
    throw std::runtime_error("the call failed");
  } catch (const std::runtime_error&) {
  }
  require(same(document, before), "a throw restores the Document too");
}

void verify_no_map_of_the_contract_hides_an_image() {
  const std::vector<std::string> unwalked = HeldImageBytes::unwalked_image_maps();
  require(unwalked.empty(),
          "a map field that can hold an image is not reached by the guard: " +
              (unwalked.empty() ? std::string() : unwalked.front()));
}

}  // namespace

int main() {
  return grparse_test::run_test_main("held-image-bytes-test", "passed", {
      verify_every_image_is_set_aside_and_comes_back,
      verify_an_image_without_bytes_stays_as_it_was,
      verify_the_bytes_come_back_when_the_scope_is_left_by_a_throw,
      verify_no_map_of_the_contract_hides_an_image,
  });
}
