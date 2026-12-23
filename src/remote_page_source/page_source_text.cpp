#include "page_source.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_field.h>

#include "grparse/pdf_backend_trailer.h"
#include "grparse/pdf_page_frame.h"
#include "grparse/unmapped_characters.h"
#include "../pdf_printed_rules.h"

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

// Born-digital coverage gate: skip OCR only when the native text layer
// looks real.
constexpr size_t kMinDigitalNonWhitespace = 32;
constexpr size_t kMinDigitalLines = 4;
constexpr double kMinDigitalVerticalCoverage = 0.12;
constexpr size_t kStrongDigitalNonWhitespace = 128;

}  // namespace


// What one page's Parse answer comes to, from its ParseStream request.
struct ParsedPage {
  std::optional<PdfPageFrame> frame;
  std::optional<pdfv1::LoadStatus> load_status;
  std::string load_detail;
  std::map<uint32_t, std::string> font_names;
  std::vector<pdfv1::TextCell> cells;
  std::vector<pdfv1::BoundingBox> images;
  std::vector<pdfv1::VectorShape> shapes;
  std::vector<pdfv1::UnmappedCharacter> unmapped;
  uint64_t characters = 0;
  // The answer against its own trailer: what the engine says it skipped,
  // and whether everything the trailer counts arrived.
  PdfParseTally tally;

  void absorb(const pdfv1::ParseResponse& message, int page_number) {
    tally.absorb(message);
    switch (message.payload_case()) {
      case pdfv1::ParseResponse::kHeader:
        load_status = message.header().capabilities().load_status();
        load_detail = message.header().capabilities().load_detail();
        for (const auto& info : message.header().pages()) {
          if (info.page_index() == static_cast<uint32_t>(page_number - 1)) {
            frame.emplace(info);
          }
        }
        break;
      case pdfv1::ParseResponse::kFonts:
        for (const auto& font : message.fonts().fonts()) {
          font_names[font.font_id()] = font.base_name();
        }
        break;
      case pdfv1::ParseResponse::kPage:
        // Cell indices count within one chunk; a page may come in several.
        for (const auto& lost : message.page().unmapped_characters()) {
          unmapped.push_back(lost);
          if (lost.has_text_cell_index()) {
            unmapped.back().set_text_cell_index(lost.text_cell_index() + static_cast<uint32_t>(cells.size()));
          }
        }
        characters += message.page().text_character_count();
        for (const auto& cell : message.page().text_cells()) {
          cells.push_back(cell);
        }
        for (const auto& image : message.page().images()) {
          images.push_back(image.bbox());
        }
        for (const auto& shape : message.page().shapes()) {
          shapes.push_back(shape);
        }
        break;
      default:
        break;
    }
  }
};

std::optional<OcrPage> RemotePdfPageSource::extract_digital_page(int page_number) const {
  check_page(page_number);
  pdfv1::ParseStreamRequest request;
  auto* parse = request.mutable_parse();
  add_page_families(parse->mutable_families());
  parse->mutable_pages()->set_begin(static_cast<uint32_t>(page_number - 1));
  parse->mutable_pages()->set_end(static_cast<uint32_t>(page_number));
  const StreamAnswer answer =
      stream_call(std::move(request), kParseDeadline, "PDF backend parse failed");
  ParsedPage parsed;
  for (const auto& message : answer.messages) {
    if (message.has_parse()) parsed.absorb(message.parse(), page_number);
  }
  check_parse_load(parsed);
  keep_warnings(page_number, parsed.tally);
  return digital_page(std::move(parsed), page_number);
}

std::vector<Warning> RemotePdfPageSource::page_warnings(int page_number) const {
  const std::lock_guard<std::mutex> lock(warnings_mutex_);
  std::vector<Warning> said;
  // The Parse answer's first, then the raster's: the order the page was
  // read in.
  for (const auto* kept : {&page_warnings_, &render_warnings_}) {
    const auto found = kept->find(page_number);
    if (found != kept->end()) said.insert(said.end(), found->second.begin(), found->second.end());
  }
  return said;
}

// Families a page's digital text needs: cells, the font table, image
// placements only (no pixels): where the page's rasters sit, for OCR; and
// the painted paths, whose straight rules draw the grid of a ruled table.
void RemotePdfPageSource::add_page_families(google::protobuf::RepeatedField<int>* families) {
  families->Add(pdfv1::PDF_FAMILY_TEXT_CELLS);
  families->Add(pdfv1::PDF_FAMILY_FONTS);
  families->Add(pdfv1::PDF_FAMILY_PLACED_IMAGES);
  families->Add(pdfv1::PDF_FAMILY_VECTOR_SHAPES);
}

// A BYTES_REQUIRED (which a stream, always carrying the bytes, should
// never see) and a HASH_MISMATCH are hard errors.
void RemotePdfPageSource::check_parse_load(const ParsedPage& parsed) {
  if (parsed.load_status == pdfv1::LOAD_STATUS_BYTES_REQUIRED ||
      parsed.load_status == pdfv1::LOAD_STATUS_HASH_MISMATCH) {
    // The bytes were already on the wire, or they did not hash to the
    // value the client computed itself.
    throw InvalidDocument(
        "PDF backend could not load the document: " +
        pdfv1::LoadStatus_Name(*parsed.load_status) +
        (parsed.load_detail.empty() ? "" : " (" + parsed.load_detail + ")"));
  }
}

// Keeps what the page's Parse answer says about itself (the trailer's
// warnings, a total that does not match what arrived) for page_warnings().
// It is kept here and not on the page returned, because a page the engine
// gave up on comes back with no text layer and so with no page to carry
// it. A later read of the same page replaces what an earlier one left.
void RemotePdfPageSource::keep_warnings(int page_number, const PdfParseTally& tally) const {
  std::vector<Warning> warnings =
      tally.warnings(backend_name_.empty() ? target_ : backend_name_, page_number);
  const std::lock_guard<std::mutex> lock(warnings_mutex_);
  if (warnings.empty()) {
    page_warnings_.erase(page_number);
  } else {
    page_warnings_[page_number] = std::move(warnings);
  }
}

// A page-space box on the raster, clipped to the page; absent when none of
// it is on the page.
std::optional<cv::Rect> RemotePdfPageSource::placed_rect(const PdfPageFrame& frame,
                                                         const pdfv1::BoundingBox& box) const {
  const auto [left, top, right, bottom] = frame.place(box);
  const cv::Point from(scaled(std::clamp(left, 0.0, frame.display_width())),
                       scaled(std::clamp(top, 0.0, frame.display_height())));
  const cv::Point to(scaled(std::clamp(right, 0.0, frame.display_width())),
                     scaled(std::clamp(bottom, 0.0, frame.display_height())));
  if (to.x <= from.x || to.y <= from.y) return std::nullopt;
  return cv::Rect(from, to);
}

std::optional<OcrPage> RemotePdfPageSource::digital_page(ParsedPage parsed, int page_number) const {
  {
    auto& frame = parsed.frame;
    auto& cells = parsed.cells;
    auto& images = parsed.images;
    auto& font_names = parsed.font_names;
    if (!frame.has_value() || frame->display_height() <= 0.0) return std::nullopt;

    OcrPage result;
    result.width = scaled(frame->display_width());
    result.height = scaled(frame->display_height());
    result.source = OcrPage::Source::kDigitalPdf;
    size_t non_whitespace_bytes = 0;
    double text_top = frame->display_height();
    double text_bottom = 0.0;
    result.lines.reserve(cells.size());
    std::map<uint32_t, size_t> line_of_cell;
    for (uint32_t index = 0; index < cells.size(); ++index) {
      const auto& cell = cells[index];
      if (cell.text().empty()) continue;
      // The fold works in the top-left frame of the rendered page. A cell
      // the file put wholly off the page (a slide's footer placeholder
      // below the sheet, a title above it) is seen by no reader and is
      // left out; one across the page edge is cut at the edge, which is
      // where it is seen.
      auto [left_pts, top_pts, right_pts, bottom_pts] = frame->place(cell.bbox());
      const double page_width = frame->display_width();
      const double page_height = frame->display_height();
      if (right_pts <= 0.0 || left_pts >= page_width || bottom_pts <= 0.0 ||
          top_pts >= page_height) {
        continue;
      }
      left_pts = std::clamp(left_pts, 0.0, page_width);
      right_pts = std::clamp(right_pts, 0.0, page_width);
      top_pts = std::clamp(top_pts, 0.0, page_height);
      bottom_pts = std::clamp(bottom_pts, 0.0, page_height);
      for (const unsigned char byte : cell.text()) {
        if (std::isspace(byte) == 0) ++non_whitespace_bytes;
      }
      text_top = std::min(text_top, top_pts);
      text_bottom = std::max(text_bottom, bottom_pts);
      const int left = scaled(left_pts);
      const int top = scaled(top_pts);
      const int right = scaled(right_pts);
      const int bottom = scaled(bottom_pts);
      OcrLine line{cell.text(),
                   {{left, top}, {right, top}, {right, bottom}, {left, bottom}},
                   std::nullopt,
                   TextOrigin::kDigitalPdf};
      if (cell.has_font_id()) {
        auto it = font_names.find(cell.font_id());
        if (it != font_names.end() && !it->second.empty()) {
          std::string font = it->second;
          // Embedded subsets carry a random six-letter prefix (ABCDEF+Real).
          if (const auto plus = font.find('+');
              plus != std::string::npos && plus + 1 < font.size()) {
            font.erase(0, plus + 1);
          }
          if (!font.empty()) line.font_name = std::move(font);
        }
      }
      if (cell.has_font_size() && cell.font_size() > 0) {
        line.font_size_pt = cell.font_size();
      }
      line_of_cell[index] = result.lines.size();
      result.lines.push_back(std::move(line));
    }
    if (result.lines.empty()) return std::nullopt;
    for (const auto& lost : parsed.unmapped) {
      UnmappedCharacter character{.raw_code = static_cast<char32_t>(lost.raw_code())};
      if (lost.has_text_cell_index()) {
        const auto line = line_of_cell.find(lost.text_cell_index());
        if (line != line_of_cell.end()) character.line = line->second;
      }
      if (lost.has_bbox()) character.box = placed_rect(*frame, lost.bbox());
      result.unmapped_characters.push_back(character);
    }
    for (const auto& bbox : images) {
      auto [left_pts, top_pts, right_pts, bottom_pts] = frame->place(bbox);
      const int left = scaled(std::clamp(left_pts, 0.0, frame->display_width()));
      const int top = scaled(std::clamp(top_pts, 0.0, frame->display_height()));
      const int right = scaled(std::clamp(right_pts, 0.0, frame->display_width()));
      const int bottom = scaled(std::clamp(bottom_pts, 0.0, frame->display_height()));
      if (right > left && bottom > top) result.image_placements.emplace_back(left, top, right - left, bottom - top);
    }
    result.printed_rules = pdf_printed_rules(parsed.shapes, *frame, render_scale_);

    const double vertical_coverage =
        (text_bottom - text_top) / frame->display_height();
    // A layer the backend says it read only part of (a trailer warning on
    // this page's text, or fewer cells than the trailer counts) is not
    // full coverage however dense the part that arrived is: the page
    // stays open to recognition, which reads what the layer lacks.
    const bool layer_cut_short = parsed.tally.reads_short(
        pdfv1::PDF_FAMILY_TEXT_CELLS, static_cast<uint32_t>(page_number - 1));
    // The characters with no text are read where they stand, unless they
    // are so many that the layer as a whole is in doubt.
    result.characters_counted = parsed.characters > 0;
    result.text_layer_unreadable =
        static_cast<double>(parsed.unmapped.size()) >
        unmapped_options().page_ocr_share * static_cast<double>(parsed.characters);
    result.skip_ocr = !layer_cut_short && !result.text_layer_unreadable &&
                      non_whitespace_bytes >= kMinDigitalNonWhitespace &&
                      result.lines.size() >= kMinDigitalLines &&
                      (vertical_coverage >= kMinDigitalVerticalCoverage ||
                       non_whitespace_bytes >= kStrongDigitalNonWhitespace);
    return result;
  }
}

}  // namespace grparse::remote_pdf
