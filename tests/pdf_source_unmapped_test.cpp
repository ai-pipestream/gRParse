// How the PDF page source takes the characters a backend lists as having no
// Unicode text: placed on the raster, tied to their line, and weighed against
// the page to decide whether the text layer still stands.
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "grparse/in_memory_document.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace {

namespace pdfv1 = grparse_test::pdfv1;
using grparse_test::FakePdfPage;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::ScopedPdfBackend;

constexpr uint32_t kCharacters = 150;

FakePdfPage page_with(size_t unmapped) {
  FakePdfPage page = grparse_test::text_page({"The quick brown fox jumps over the lazy dog",
                                              "Pack my box with five dozen liquor jugs",
                                              "How vexingly quick daft zebras jump",
                                              "Sphinx of black quartz judge my vow"});
  page.text_character_count = kCharacters;
  for (size_t i = 0; i < unmapped; ++i) {
    pdfv1::UnmappedCharacter lost;
    lost.set_raw_code(2);
    lost.mutable_bbox()->set_x0(72);
    lost.mutable_bbox()->set_y0(100);
    lost.mutable_bbox()->set_x1(84);
    lost.mutable_bbox()->set_y1(124);
    page.unmapped.push_back(lost);
  }
  if (unmapped > 0) {
    page.warnings = {{"characters have no Unicode mapping", pdfv1::PDF_FAMILY_TEXT_CELLS,
                      pdfv1::PARSE_WARNING_CODE_UNMAPPED_CHARACTERS}};
  }
  return page;
}

std::shared_ptr<grparse::PageSource> open_page(ScopedPdfBackend& backend, FakePdfPage page) {
  static int serial = 0;
  const std::string bytes = "%PDF-unmapped-" + std::to_string(++serial);
  backend.backend().add_document(bytes, {std::move(page)});
  return grparse::open_in_memory_document(std::make_shared<const std::string>(bytes), true, 144.0);
}

void verify_a_few_unmapped_characters_keep_the_text_layer() {
  ScopedPdfBackend backend;
  FakePdfPage page = page_with(2);
  page.unmapped[1].set_text_cell_index(3);
  const auto source = open_page(backend, page);
  const auto read = source->extract_digital_page(1);
  require(read.has_value() && read->skip_ocr, "two characters of 150 do not send the page to OCR");
  require_equal(read->unmapped_characters.size(), size_t{2}, "both are on the page");
  const auto& loose = read->unmapped_characters[0];
  require(loose.box == cv::Rect(144, 1336, 24, 48), "placed on the raster, top-down");
  require(!loose.line.has_value() && loose.raw_code == 2, "in no line, with its raw code");
  require(read->unmapped_characters[1].line == 3, "the other is tied to its line");
  require_equal(source->page_warnings(1).size(), size_t{1}, "the engine's warning still reaches the caller");
}

void verify_a_page_full_of_them_is_recognized_whole() {
  ScopedPdfBackend backend;
  const auto read = open_page(backend, page_with(kCharacters / 2))->extract_digital_page(1);
  require(read.has_value() && !read->skip_ocr && read->text_layer_unreadable, "half the characters unmapped is a layer in doubt");
}

// A backend that warns but lists nothing (an older build) cannot say where
// the characters are: the page goes to OCR whole.
void verify_a_backend_without_the_list_sends_the_page_to_ocr() {
  ScopedPdfBackend backend;
  FakePdfPage page = page_with(1);
  page.unmapped.clear();
  page.text_character_count.reset();
  for (const auto code : {pdfv1::PARSE_WARNING_CODE_UNMAPPED_CHARACTERS, pdfv1::PARSE_WARNING_CODE_UNSPECIFIED}) {
    page.warnings[0].code = code;
    const auto read = open_page(backend, page)->extract_digital_page(1);
    require(read.has_value() && !read->skip_ocr, "unlisted characters keep the gate shut");
  }
}

// Other losses on the same page are not excused by the list.
void verify_another_warning_still_counts() {
  ScopedPdfBackend backend;
  FakePdfPage page = page_with(1);
  page.warnings.push_back({"content stream 7 0 R is damaged", pdfv1::PDF_FAMILY_TEXT_CELLS});
  const auto read = open_page(backend, page)->extract_digital_page(1);
  require(read.has_value() && !read->skip_ocr, "a damaged stream still sends the page to OCR");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("pdf-source-unmapped-test", {
      verify_a_few_unmapped_characters_keep_the_text_layer,
      verify_a_page_full_of_them_is_recognized_whole,
      verify_a_backend_without_the_list_sends_the_page_to_ocr,
      verify_another_warning_still_counts,
  });
}
