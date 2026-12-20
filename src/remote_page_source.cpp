#include "grparse/remote_page_source.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/imgproc.hpp>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/pdf_backend_trailer.h"
#include "grparse/pdf_page_frame.h"
#include "grparse/unmapped_characters.h"
#include "pdf_printed_rules.h"
#include "raster_adopt.h"
#include "targets/sha256.h"

namespace grparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr double kPdfUserSpaceDpi = 72.0;

// A hung backend must not hang the document; consensus mode multiplies
// the exposure, so each RPC carries a deadline sized to its work, or the
// request's own deadline when that comes sooner.
constexpr auto kParseDeadline = std::chrono::seconds(300);
constexpr auto kRenderDeadline = std::chrono::seconds(600);

// The open of every ParseStream carries the document's sha256, so the
// backend checks the bytes it assembled (LOAD_STATUS_HASH_MISMATCH) and may
// cache them under the hash for the form-field read's hash-only Parse.
// GRPARSE_PDF_BACKEND_HANDSHAKE=off leaves the hash out (and makes that
// read send the bytes); read per opened document, the way
// GRPARSE_PDF_BACKEND itself is read.
bool handshake_enabled() {
  const char* configured = std::getenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
  return configured == nullptr || std::string_view(configured) != "off";
}

// Born-digital coverage gate: skip OCR only when the native text layer
// looks real.
constexpr size_t kMinDigitalNonWhitespace = 32;
constexpr size_t kMinDigitalLines = 4;
constexpr double kMinDigitalVerticalCoverage = 0.12;
constexpr size_t kStrongDigitalNonWhitespace = 128;

// Names the limit that ends a backend call at `until`.
std::string limit_text(std::chrono::system_clock::time_point deadline,
                       std::chrono::system_clock::time_point until, std::chrono::seconds budget) {
  if (until >= deadline) return "the request's deadline";
  return "the backend call's " + std::to_string(budget.count()) + " s limit";
}

// A failed backend call. Outages, deadlines and cancellation keep their
// gRPC code (PdfBackendUnavailable); anything else is the backend refusing
// the document, which stays INVALID_ARGUMENT.
[[noreturn]] void throw_backend_failure(const std::string& what, const grpc::Status& status) {
  const std::string message = what + ": " + status.error_message();
  switch (status.error_code()) {
    case grpc::StatusCode::UNAVAILABLE:
      throw PdfBackendUnavailable(message, PdfBackendFailure::kUnavailable);
    case grpc::StatusCode::DEADLINE_EXCEEDED:
      throw PdfBackendUnavailable(message, PdfBackendFailure::kDeadlineExceeded);
    case grpc::StatusCode::CANCELLED:
      throw PdfBackendUnavailable(message, PdfBackendFailure::kCancelled);
    case grpc::StatusCode::RESOURCE_EXHAUSTED:
      throw PdfBackendUnavailable(message, PdfBackendFailure::kResourceExhausted);
    default:
      throw InvalidDocument(message);
  }
}

// Upload frame size: the collector streams' (collectors/collector_support.h),
// small enough to interleave with the page requests that share the stream's
// write side.
constexpr size_t kStreamChunkBytes = 256U * 1024U;

// How long closing a session waits for the backend's ParseStreamDone after
// the half-close before cancelling the call.
constexpr auto kStreamCloseGrace = std::chrono::seconds(5);

// The answer to one ParseStream request.
struct StreamAnswer {
  std::vector<pdfv1::ParseStreamResponse> messages;
  // How the request ended; unset when the stream ended first.
  std::optional<pdfv1::RequestDone> done;
  // The stream's status when it ended before the request did.
  grpc::Status stream_status;
};

// One open ParseStream: the document uploads on its own thread while a
// reader thread files every response under its request_id, so page requests
// from any thread share the stream and the bytes go up once. This is the
// ConcurrentUpload pattern of the collector clients, except that the upload
// does not half-close: the stream stays open for the page requests that
// follow, and Close() half-closes it.
class ParseStreamSession {
 public:
  ParseStreamSession(pdfv1::PdfBackendService::Stub* stub,
                     std::shared_ptr<const std::string> bytes,
                     const pdfv1::ParseStreamOpen& open,
                     std::chrono::system_clock::time_point deadline)
      : bytes_(std::move(bytes)) {
    context_.set_deadline(deadline);
    pending_[0];  // the open's own answer
    stream_ = stub->ParseStream(&context_);
    reader_ = std::thread([this] { read_loop(); });
    upload_ = std::thread([this, open] { upload(open); });
  }
  ParseStreamSession(const ParseStreamSession&) = delete;
  ParseStreamSession& operator=(const ParseStreamSession&) = delete;
  ~ParseStreamSession() { close(); }

  grpc::ClientContext* context() { return &context_; }

  uint32_t next_id() { return next_id_.fetch_add(1); }

  bool ended() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return ended_;
  }

  // Registers id's answer slot and sends the request. A request sent after
  // the stream ended is answered by Await with the stream's status.
  void send(uint32_t id, const pdfv1::ParseStreamRequest& request) {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      if (ended_) return;
      pending_[id];
    }
    write(request);
  }

  // Waits for request id to end, or for the stream to. False when `until`
  // passed first; the caller then abandons the request.
  bool await(uint32_t id, std::chrono::system_clock::time_point until, StreamAnswer* out) {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool settled = changed_.wait_until(lock, until, [&] {
      const auto it = pending_.find(id);
      return ended_ || (it != pending_.end() && it->second.done.has_value());
    });
    if (!settled) return false;
    auto it = pending_.find(id);
    if (it != pending_.end()) {
      *out = std::move(it->second);
      pending_.erase(it);
    }
    if (!out->done.has_value()) out->stream_status = status_;
    return true;
  }

  // Stops a request its caller gave up on; its late messages are dropped.
  void abandon(uint32_t id) {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      pending_.erase(id);
    }
    pdfv1::ParseStreamRequest cancel;
    cancel.mutable_cancel()->set_request_id(id);
    write(cancel);
  }

 private:
  bool write(const pdfv1::ParseStreamRequest& message) {
    const std::lock_guard<std::mutex> lock(write_mutex_);
    if (writes_closed_) return false;
    if (!stream_->Write(message)) writes_closed_ = true;
    return !writes_closed_;
  }

  void upload(const pdfv1::ParseStreamOpen& open) {
    pdfv1::ParseStreamRequest message;
    *message.mutable_open() = open;
    if (!write(message)) return;
    const std::string& bytes = *bytes_;
    size_t offset = 0;
    do {
      const size_t length = std::min(kStreamChunkBytes, bytes.size() - offset);
      message.Clear();
      auto* chunk = message.mutable_chunk();
      chunk->set_offset(offset);
      chunk->set_data(bytes.data() + offset, length);
      offset += length;
      chunk->set_last(offset >= bytes.size());
      if (!write(message)) return;
    } while (offset < bytes.size());
    uploaded_.store(true);
  }

  void read_loop() {
    pdfv1::ParseStreamResponse message;
    while (stream_->Read(&message)) {
      if (message.has_done()) continue;
      const std::lock_guard<std::mutex> lock(mutex_);
      auto it = pending_.find(message.request_id());
      if (it == pending_.end()) continue;
      if (message.has_request_done()) {
        it->second.done = message.request_done();
        changed_.notify_all();
      } else {
        it->second.messages.push_back(std::move(message));
      }
    }
    grpc::Status status;
    {
      // Finish must not race a Write: the write side closes first.
      const std::lock_guard<std::mutex> lock(write_mutex_);
      writes_closed_ = true;
      status = stream_->Finish();
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    ended_ = true;
    status_ = status;
    changed_.notify_all();
  }

  // Half-closes once the upload is through and lets the backend end the
  // stream; an upload still running, or a backend that does not end the
  // stream in time, is cancelled.
  void close() {
    if (!uploaded_.load()) context_.TryCancel();
    if (upload_.joinable()) upload_.join();
    {
      const std::lock_guard<std::mutex> lock(write_mutex_);
      if (!writes_closed_) {
        stream_->WritesDone();
        writes_closed_ = true;
      }
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (!changed_.wait_for(lock, kStreamCloseGrace, [this] { return ended_; })) {
        context_.TryCancel();
      }
    }
    if (reader_.joinable()) reader_.join();
  }

  std::shared_ptr<const std::string> bytes_;
  grpc::ClientContext context_;
  std::unique_ptr<grpc::ClientReaderWriter<pdfv1::ParseStreamRequest, pdfv1::ParseStreamResponse>>
      stream_;
  std::mutex write_mutex_;
  bool writes_closed_ = false;
  std::atomic<bool> uploaded_{false};
  std::atomic<uint32_t> next_id_{1};
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<uint32_t, StreamAnswer> pending_;
  bool ended_ = false;
  grpc::Status status_;
  std::thread reader_;
  std::thread upload_;
};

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

class RemotePdfPageSource final : public PageSource {
 public:
  RemotePdfPageSource(std::shared_ptr<const std::string> bytes,
                      const std::string& target, double render_dpi,
                      std::string precomputed_sha256)
      : bytes_(std::move(bytes)),
        handshake_(handshake_enabled()),
        sha256_(handshake_ ? (precomputed_sha256.empty()
                                  ? targets::sha256_hex(*bytes_)
                                  : std::move(precomputed_sha256))
                           : std::string()),
        render_dpi_(render_dpi),
        render_scale_(render_dpi / kPdfUserSpaceDpi),
        target_(target),
        stub_(pdfv1::PdfBackendService::NewStub(pdf_backend_channel(target))) {}

  ~RemotePdfPageSource() override { release_session(); }

  RemotePdfPageSource(const RemotePdfPageSource&) = delete;
  RemotePdfPageSource& operator=(const RemotePdfPageSource&) = delete;

  int page_count() const override {
    open();
    return pages_;
  }

  uint64_t page_pixels(int page_number) const override {
    open();
    const auto found = page_pixels_.find(page_number);
    return found == page_pixels_.end() ? 0 : found->second;
  }

  std::string backend_name() const override {
    open();
    return backend_name_;
  }

  void set_passwords(const DocumentPasswords& passwords) override {
    const std::lock_guard<std::mutex> lock(open_mutex_);
    candidates_ = passwords;
  }

  std::optional<OcrPage> extract_digital_page(int page_number) const override {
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

  std::vector<Warning> page_warnings(int page_number) const override {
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
  static void add_page_families(google::protobuf::RepeatedField<int>* families) {
    families->Add(pdfv1::PDF_FAMILY_TEXT_CELLS);
    families->Add(pdfv1::PDF_FAMILY_FONTS);
    families->Add(pdfv1::PDF_FAMILY_PLACED_IMAGES);
    families->Add(pdfv1::PDF_FAMILY_VECTOR_SHAPES);
  }

  // A BYTES_REQUIRED (which a stream, always carrying the bytes, should
  // never see) and a HASH_MISMATCH are hard errors.
  static void check_parse_load(const ParsedPage& parsed) {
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
  void keep_warnings(int page_number, const PdfParseTally& tally) const {
    std::vector<Warning> warnings =
        tally.warnings(backend_name_.empty() ? target_ : backend_name_, page_number);
    const std::lock_guard<std::mutex> lock(warnings_mutex_);
    if (warnings.empty()) {
      page_warnings_.erase(page_number);
    } else {
      page_warnings_[page_number] = std::move(warnings);
    }
  }

  // Keeps what the page's Render answer said about its raster (content the
  // engine skipped or repaired while drawing) for page_warnings(), beside
  // what the page's Parse answer said. A later render of the same page
  // replaces what an earlier one left.
  void keep_render_warnings(
      int page_number,
      const google::protobuf::RepeatedPtrField<pdfv1::ParseWarning>& said) const {
    std::vector<Warning> warnings =
        render_warnings(backend_name_.empty() ? target_ : backend_name_, page_number, said);
    const std::lock_guard<std::mutex> lock(warnings_mutex_);
    if (warnings.empty()) {
      render_warnings_.erase(page_number);
    } else {
      render_warnings_[page_number] = std::move(warnings);
    }
  }

  // A page-space box on the raster, clipped to the page; absent when none of
  // it is on the page.
  std::optional<cv::Rect> placed_rect(const PdfPageFrame& frame, const pdfv1::BoundingBox& box) const {
    const auto [left, top, right, bottom] = frame.place(box);
    const cv::Point from(scaled(std::clamp(left, 0.0, frame.display_width())),
                         scaled(std::clamp(top, 0.0, frame.display_height())));
    const cv::Point to(scaled(std::clamp(right, 0.0, frame.display_width())),
                       scaled(std::clamp(bottom, 0.0, frame.display_height())));
    if (to.x <= from.x || to.y <= from.y) return std::nullopt;
    return cv::Rect(from, to);
  }

  std::optional<OcrPage> digital_page(ParsedPage parsed, int page_number) const {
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

  void set_deadline(std::chrono::system_clock::time_point deadline) override {
    const std::lock_guard<std::mutex> lock(calls_mutex_);
    deadline_ = deadline;
  }

  void cancel() override {
    const std::lock_guard<std::mutex> lock(calls_mutex_);
    cancelled_ = true;
    for (grpc::ClientContext* context : calls_) context->TryCancel();
  }

  cv::Mat render_page(int page_number) const override {
    check_page(page_number);
    pdfv1::ParseStreamRequest request;
    auto* render = request.mutable_render();
    render->set_dpi(render_dpi_);
    render->set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
    render->mutable_pages()->set_begin(static_cast<uint32_t>(page_number - 1));
    render->mutable_pages()->set_end(static_cast<uint32_t>(page_number));
    StreamAnswer answer =
        stream_call(std::move(request), kRenderDeadline, "PDF backend render failed");
    cv::Mat rendered;
    google::protobuf::RepeatedPtrField<pdfv1::ParseWarning> said;
    for (auto& message : answer.messages) {
      if (!message.has_render()) continue;
      auto& frame = *message.mutable_render();
      if (frame.has_head() && frame.head().load_status() != pdfv1::LOAD_STATUS_OK) {
        throw InvalidDocument(
            "PDF backend could not load the document: " +
            pdfv1::LoadStatus_Name(frame.head().load_status()) +
            (frame.head().load_detail().empty() ? "" : " (" + frame.head().load_detail() + ")"));
      }
      if (!frame.has_raster()) continue;
      cv::Mat page = page_raster(frame.mutable_raster(), page_number);
      if (page.empty()) continue;
      rendered = std::move(page);
      // The raster kept is the one whose warnings are kept.
      said = frame.warnings();
    }
    if (rendered.empty()) {
      throw InvalidDocument("PDF page could not be rendered by the backend");
    }
    keep_render_warnings(page_number, said);
    return rendered;
  }

 private:
  // The opening call, made once on first use rather than in the
  // constructor, so a caller can tie the source to its request
  // (set_deadline(), cancel()) before any backend call: the open then
  // honors the request's deadline and cancellation like every later call.
  // A failed open is remembered and every later use fails the same way.
  void open() const {
    const std::lock_guard<std::mutex> lock(open_mutex_);
    if (open_failure_) std::rethrow_exception(open_failure_);
    if (pages_ > 0) return;
    try {
      probe();
    } catch (...) {
      open_failure_ = std::current_exception();
      throw;
    }
  }

  void probe() const {
    pdfv1::ProbeResponse response = open_with(nullptr);
    // A document that will not open without a password tries the request's
    // candidates in order; the first that opens it is kept for a session
    // opened again later (current_session()), which loads the document
    // afresh.
    if (password_status(response.capabilities().load_status()) && !candidates_.empty()) {
      for (const std::string& candidate : candidates_.candidates) {
        response = open_with(&candidate);
        if (response.capabilities().load_status() == pdfv1::LOAD_STATUS_OK) {
          password_ = candidate;
          break;
        }
        if (!password_status(response.capabilities().load_status())) break;
      }
    }
    const auto& caps = response.capabilities();
    if (password_status(caps.load_status())) {
      // One verdict whatever was tried, so a client branches on a single
      // token; how many candidates failed is said, never which, and the
      // backend's detail on a failed attempt is left out.
      std::string why;
      if (!candidates_.empty()) {
        why = " (" + password_attempt_clause(candidates_) + ")";
      } else if (caps.has_load_detail()) {
        why = " (" + caps.load_detail() + ")";
      }
      throw InvalidDocument("PDF backend could not load the document: " +
                            pdfv1::LoadStatus_Name(pdfv1::LOAD_STATUS_PASSWORD_REQUIRED) + why);
    }
    if (caps.load_status() != pdfv1::LOAD_STATUS_OK) {
      // A BYTES_REQUIRED here means the backend asked for bytes the open
      // carried; a HASH_MISMATCH means the bytes did not hash to the value
      // the client computed itself. Both are hard errors, as is every other
      // non-OK verdict.
      throw InvalidDocument(
          "PDF backend could not load the document: " +
          pdfv1::LoadStatus_Name(caps.load_status()) +
          (caps.has_load_detail() ? " (" + caps.load_detail() + ")" : ""));
    }
    pages_ = static_cast<int>(caps.page_count());
    if (pages_ <= 0) throw InvalidDocument("PDF does not contain a renderable page");
    backend_name_ = caps.backend_name();
  }

  // The opening call, with `password` when one is given: a ParseStream
  // whose open answers with the header alone, which uploads the document
  // and keeps the stream for every later page call. Its header is returned
  // in the shape of a Probe answer for probe().
  pdfv1::ProbeResponse open_with(const std::string* password) const {
    std::shared_ptr<ParseStreamSession> session;
    const pdfv1::ParseHeader header = start_session(password, &session);
    pdfv1::ProbeResponse response;
    *response.mutable_capabilities() = header.capabilities();
    keep_page_pixels(header);
    auto* caps = response.mutable_capabilities();
    if (caps->load_status() == pdfv1::LOAD_STATUS_OK && caps->page_count() == 0) {
      caps->set_page_count(static_cast<uint32_t>(header.pages_size()));
    }
    if (session != nullptr) {
      const std::lock_guard<std::mutex> lock(session_mutex_);
      retire(std::move(session_));
      session_ = std::move(session);
    }
    return response;
  }

  // The size each page renders at, from the inventory the open answers with.
  void keep_page_pixels(const pdfv1::ParseHeader& header) const {
    page_pixels_.clear();
    for (const auto& page : header.pages()) {
      const double pixels =
          page.width_pts() * render_scale_ * page.height_pts() * render_scale_;
      if (!(pixels > 0.0)) continue;  // no size, or not a number
      page_pixels_[static_cast<int>(page.page_index()) + 1] =
          pixels < 1e18 ? static_cast<uint64_t>(pixels) : uint64_t{1000000000000000000};
    }
  }

  // Opens a ParseStream session and waits for the open's header. A backend
  // that does not serve ParseStream (UNIMPLEMENTED) is refused: there is no
  // per-page fallback. On a header that loaded the document, *out holds the
  // live session, registered for cancel(); otherwise the session is closed.
  pdfv1::ParseHeader start_session(
      const std::string* password, std::shared_ptr<ParseStreamSession>* out) const {
    pdfv1::ParseStreamOpen open;
    open.set_header_only(true);
    if (!sha256_.empty()) open.set_sha256(sha256_);
    open.set_declared_size(bytes_->size());
    if (password != nullptr) open.set_password(*password);
    std::chrono::system_clock::time_point deadline;
    {
      const std::lock_guard<std::mutex> lock(calls_mutex_);
      if (cancelled_) {
        throw PdfBackendUnavailable("PDF backend call cancelled", PdfBackendFailure::kCancelled);
      }
      deadline = deadline_;
    }
    // The session lives as long as the request may, so its own deadline is
    // the request's; each page call bounds its wait by its own budget.
    auto session = std::make_shared<ParseStreamSession>(stub_.get(), bytes_, open, deadline);
    {
      const std::lock_guard<std::mutex> lock(calls_mutex_);
      if (cancelled_) session->context()->TryCancel();
      calls_.insert(session->context());
    }
    // The open carries the upload, so it gets the Parse budget.
    StreamAnswer answer;
    const auto until = std::min(deadline, std::chrono::system_clock::now() + kParseDeadline);
    if (!session->await(0, until, &answer)) {
      retire(std::move(session));
      throw PdfBackendUnavailable("PDF backend open timed out (" +
                                      limit_text(deadline, until, kParseDeadline) + " ran out)",
                                  PdfBackendFailure::kDeadlineExceeded);
    }
    if (!answer.done.has_value()) {
      retire(std::move(session));
      if (answer.stream_status.error_code() == grpc::StatusCode::UNIMPLEMENTED) {
        throw PdfBackendUnavailable(
            "PDF backend " + target_ +
                " does not serve ParseStream (UNIMPLEMENTED): it was built before the RPC; "
                "deploy a grpc-pdfium, grpc-qparse or grpc-poppler image from current main",
            PdfBackendFailure::kUnavailable);
      }
      throw_backend_failure("PDF backend unreachable", answer.stream_status);
    }
    std::optional<pdfv1::ParseHeader> header;
    for (const auto& message : answer.messages) {
      if (message.has_parse() && message.parse().has_header()) {
        header = message.parse().header();
        break;
      }
    }
    if (!header.has_value()) {
      retire(std::move(session));
      check_outcome(*answer.done, "PDF backend open failed");
      throw InvalidDocument("PDF backend opened the stream without a header");
    }
    if (header->capabilities().load_status() == pdfv1::LOAD_STATUS_OK) {
      *out = std::move(session);
    } else {
      retire(std::move(session));
    }
    return *std::move(header);
  }

  // Unregisters a session from cancel() and lets it close.
  void retire(std::shared_ptr<ParseStreamSession> session) const {
    if (session == nullptr) return;
    {
      const std::lock_guard<std::mutex> lock(calls_mutex_);
      calls_.erase(session->context());
    }
    session.reset();
  }

  void release_session() const {
    std::shared_ptr<ParseStreamSession> session;
    {
      const std::lock_guard<std::mutex> lock(session_mutex_);
      session = std::move(session_);
    }
    retire(std::move(session));
  }

  // The live session, opened afresh (one more upload) when the last one
  // ended, so one lost stream does not fail the rest of the document.
  std::shared_ptr<ParseStreamSession> current_session() const {
    const std::lock_guard<std::mutex> lock(session_mutex_);
    if (session_ != nullptr && !session_->ended()) return session_;
    retire(std::move(session_));
    std::shared_ptr<ParseStreamSession> session;
    const pdfv1::ParseHeader header =
        start_session(password_.has_value() ? &*password_ : nullptr, &session);
    if (session == nullptr) {
      throw InvalidDocument("PDF backend could not load the document: " +
                            pdfv1::LoadStatus_Name(header.capabilities().load_status()));
    }
    session_ = session;
    return session;
  }

  // A request that did not end OK fails the call the way the unary RPC's
  // status would have.
  static void check_outcome(const pdfv1::RequestDone& done, const std::string& what) {
    const std::string message =
        what + ": " + pdfv1::RequestOutcome_Name(done.outcome()) +
        (done.has_detail() && !done.detail().empty() ? " (" + done.detail() + ")" : "");
    switch (done.outcome()) {
      case pdfv1::REQUEST_OUTCOME_OK:
        return;
      case pdfv1::REQUEST_OUTCOME_CANCELLED:
        throw PdfBackendUnavailable(message, PdfBackendFailure::kCancelled);
      case pdfv1::REQUEST_OUTCOME_RESOURCE_EXHAUSTED:
        throw PdfBackendUnavailable(message, PdfBackendFailure::kResourceExhausted);
      case pdfv1::REQUEST_OUTCOME_DEADLINE_EXCEEDED:
        throw PdfBackendUnavailable(message, PdfBackendFailure::kDeadlineExceeded);
      default:
        throw InvalidDocument(message);
    }
  }

  // One page request over the session: sent with a fresh request_id and
  // waited for no longer than the call's budget or the request's deadline;
  // a request given up on is cancelled on the stream, which stays open.
  StreamAnswer stream_call(pdfv1::ParseStreamRequest request, std::chrono::seconds budget,
                           const std::string& what) const {
    std::chrono::system_clock::time_point until;
    std::string limit;
    {
      const std::lock_guard<std::mutex> lock(calls_mutex_);
      if (cancelled_) {
        throw PdfBackendUnavailable("PDF backend call cancelled", PdfBackendFailure::kCancelled);
      }
      until = std::min(deadline_, std::chrono::system_clock::now() + budget);
      limit = limit_text(deadline_, until, budget);
    }
    const std::shared_ptr<ParseStreamSession> session = current_session();
    const uint32_t id = session->next_id();
    if (request.has_parse()) {
      request.mutable_parse()->set_request_id(id);
    } else {
      request.mutable_render()->set_request_id(id);
    }
    session->send(id, request);
    StreamAnswer answer;
    if (!session->await(id, until, &answer)) {
      session->abandon(id);
      throw PdfBackendUnavailable(what + ": deadline exceeded (" + limit + " ran out)",
                                  PdfBackendFailure::kDeadlineExceeded);
    }
    if (!answer.done.has_value()) throw_backend_failure(what, answer.stream_status);
    check_outcome(*answer.done, what);
    return answer;
  }

  static bool password_status(pdfv1::LoadStatus status) {
    return status == pdfv1::LOAD_STATUS_PASSWORD_REQUIRED ||
           status == pdfv1::LOAD_STATUS_PASSWORD_INCORRECT;
  }

  void check_page(int page_number) const {
    open();
    if (page_number < 1 || page_number > pages_) {
      throw InvalidDocument("PDF page number is out of range");
    }
  }

  int scaled(double user_space_units) const {
    return static_cast<int>(std::lround(user_space_units * render_scale_));
  }

  // One raster of the requested page in the fold's BGR at render_dpi; empty
  // for a zero-sized one, which the caller skips.
  // The page in `raster`, as BGR at the render DPI. A BGR8 raster (what
  // gRParse asks for) keeps the bytes that arrived: its pixels move out of
  // the response into the image instead of being copied (#528).
  cv::Mat page_raster(pdfv1::PageRaster* raster, int page_number) const {
    if (raster->width_px() == 0 || raster->height_px() == 0) return {};
    if (raster->page_index() != static_cast<uint32_t>(page_number - 1)) {
      throw InvalidDocument("PDF backend answered with a raster for page " +
                            std::to_string(raster->page_index() + 1) + " instead of page " +
                            std::to_string(page_number));
    }
    const cv::Mat view = raster_view(*raster);  // checks the raster's layout
    cv::Mat bgr = raster->pixel_format() == pdfv1::PIXEL_FORMAT_BGR8
                      ? adopt_raster_pixels(raster->mutable_pixels(), view.rows, view.cols,
                                            view.type(), view.step)
                      : to_bgr(view, raster->pixel_format());
    return at_render_dpi(std::move(bgr), raster->dpi());
  }

  // The raster is the backend's word on its own layout; a short or
  // inconsistent one is a failed page (InvalidDocument, so consensus falls
  // over to the next leg), never an out-of-bounds read.
  static cv::Mat raster_view(const pdfv1::PageRaster& raster) {
    int channels = 0;
    switch (raster.pixel_format()) {
      case pdfv1::PIXEL_FORMAT_GRAY8:
        channels = 1;
        break;
      case pdfv1::PIXEL_FORMAT_RGB8:
      case pdfv1::PIXEL_FORMAT_BGR8:
        channels = 3;
        break;
      case pdfv1::PIXEL_FORMAT_RGBA8:
      case pdfv1::PIXEL_FORMAT_BGRA8:
        channels = 4;
        break;
      default:
        throw InvalidDocument("PDF backend answered with an unknown pixel format");
    }
    constexpr uint64_t kMaxDim = static_cast<uint64_t>(std::numeric_limits<int>::max());
    const uint64_t width = raster.width_px();
    const uint64_t height = raster.height_px();
    const uint64_t stride = raster.stride_bytes();
    // The wire fields are 32-bit, so these 64-bit products cannot wrap
    // today; the checked multiply keeps that true if a field ever widens.
    uint64_t row_bytes = 0;
    uint64_t total_bytes = 0;
    const bool wraps = __builtin_mul_overflow(width, static_cast<uint64_t>(channels), &row_bytes) ||
                       __builtin_mul_overflow(height, stride, &total_bytes);
    if (wraps || width > kMaxDim || height > kMaxDim || stride < row_bytes ||
        raster.pixels().size() < total_bytes) {
      throw InvalidDocument("PDF backend answered with a malformed raster (" +
                            std::to_string(width) + "x" + std::to_string(height) + ", stride " +
                            std::to_string(stride) + ", " +
                            std::to_string(raster.pixels().size()) + " bytes)");
    }
    return cv::Mat(static_cast<int>(height), static_cast<int>(width), CV_8UC(channels),
                   const_cast<char*>(raster.pixels().data()), stride);
  }

  // Digital-text boxes scale by render_dpi/72, so a raster a backend
  // rendered at another DPI (one that clamps it, say) is resized to the
  // requested one; boxes and pixels then share one frame. A raster without
  // a stated DPI is taken as rendered at the requested one.
  cv::Mat at_render_dpi(cv::Mat image, double raster_dpi) const {
    if (!(raster_dpi > 0.0) || !std::isfinite(raster_dpi)) return image;
    const double factor = render_dpi_ / raster_dpi;
    const double width = std::round(image.cols * factor);
    const double height = std::round(image.rows * factor);
    if (std::abs(width - image.cols) <= 1.0 && std::abs(height - image.rows) <= 1.0) return image;
    // A raster's stated DPI is the backend's word; a tiny one would scale a
    // small raster to an allocation the size of the whole budget, so the
    // resized page is held to the same pixel cap as a decoded image.
    if (width < 1.0 || height < 1.0 || width > std::numeric_limits<int>::max() ||
        height > std::numeric_limits<int>::max() ||
        width * height > static_cast<double>(max_image_pixels())) {
      throw InvalidDocument("PDF backend raster DPI is out of range");
    }
    cv::Mat resized;
    cv::resize(image, resized, cv::Size(static_cast<int>(width), static_cast<int>(height)), 0, 0,
               factor < 1.0 ? cv::INTER_AREA : cv::INTER_LINEAR);
    return resized;
  }

  // The fold consumes BGR (what the raster path decodes to); backends may
  // answer in their native layout.
  static cv::Mat to_bgr(const cv::Mat& view, pdfv1::PixelFormat format) {
    cv::Mat out;
    switch (format) {
      case pdfv1::PIXEL_FORMAT_BGR8:
        return view.clone();
      case pdfv1::PIXEL_FORMAT_RGB8:
        cv::cvtColor(view, out, cv::COLOR_RGB2BGR);
        return out;
      case pdfv1::PIXEL_FORMAT_RGBA8:
        cv::cvtColor(view, out, cv::COLOR_RGBA2BGR);
        return out;
      case pdfv1::PIXEL_FORMAT_BGRA8:
        cv::cvtColor(view, out, cv::COLOR_BGRA2BGR);
        return out;
      case pdfv1::PIXEL_FORMAT_GRAY8:
        cv::cvtColor(view, out, cv::COLOR_GRAY2BGR);
        return out;
      default:
        throw InvalidDocument("PDF backend answered with an unknown pixel format");
    }
  }

  std::shared_ptr<const std::string> bytes_;
  const bool handshake_;
  const std::string sha256_;
  const double render_dpi_;
  const double render_scale_;
  const std::string target_;
  std::unique_ptr<pdfv1::PdfBackendService::Stub> stub_;
  // The ParseStream session page calls share; replaced when it ends.
  mutable std::mutex session_mutex_;
  mutable std::shared_ptr<ParseStreamSession> session_;
  // Set once by open(), under open_mutex_.
  mutable std::mutex open_mutex_;
  mutable std::exception_ptr open_failure_;
  mutable int pages_ = 0;
  mutable std::string backend_name_;
  mutable std::unordered_map<int, uint64_t> page_pixels_;
  // The request's candidates (set_passwords(), before the first use) and
  // the one that opened the document, chosen once by open() under
  // open_mutex_; every later call happens after open() returned.
  DocumentPasswords candidates_;
  mutable std::optional<std::string> password_;
  // Guards the request ties: set_deadline() and cancel() arrive from other
  // threads than the page calls.
  mutable std::mutex calls_mutex_;
  std::chrono::system_clock::time_point deadline_ = std::chrono::system_clock::time_point::max();
  bool cancelled_ = false;
  mutable std::set<grpc::ClientContext*> calls_;
  // What each page's latest Parse answer said about itself, by one-based
  // page number; pages are read from several threads.
  mutable std::mutex warnings_mutex_;
  mutable std::map<int, std::vector<Warning>> page_warnings_;
  // What each page's latest Render answer said about its raster, same key
  // and same mutex.
  mutable std::map<int, std::vector<Warning>> render_warnings_;
};

}  // namespace

std::optional<std::string> remote_pdf_backend_target() {
  const char* value = std::getenv("GRPARSE_PDF_BACKEND");
  if (value == nullptr) return std::nullopt;
  std::string target(value);
  const auto begin = target.find_first_not_of(" \t");
  if (begin == std::string::npos) {
    // The empty value means no backend is configured; a whitespace-only
    // value is a typo that must fail loudly, not dial the literal string.
    if (target.empty()) return std::nullopt;
    throw std::invalid_argument(
        "GRPARSE_PDF_BACKEND is whitespace-only; unset it or name a backend "
        "target");
  }
  const auto end = target.find_last_not_of(" \t");
  target = target.substr(begin, end - begin + 1);
  // The in-process poppler path is gone; dialing a host by that name would
  // fail every PDF at request time instead of at startup. A consensus list
  // is checked entry by entry.
  size_t start = 0;
  bool inprocess = false;
  while (start <= target.size()) {
    const size_t comma = std::min(target.find(',', start), target.size());
    std::string_view entry(target.data() + start, comma - start);
    while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t')) entry.remove_prefix(1);
    while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t')) entry.remove_suffix(1);
    if (entry == "inprocess") inprocess = true;
    start = comma + 1;
  }
  if (inprocess) {
    throw std::invalid_argument(
        "GRPARSE_PDF_BACKEND=inprocess is no longer supported: gRParse links "
        "no PDF engine; name a PdfBackendService target such as pdfium:50069");
  }
  return target;
}

namespace {

std::mutex& pdf_backend_channel_mutex() {
  static std::mutex mutex;
  return mutex;
}

// Guarded by pdf_backend_channel_mutex().
CollectorChannelOptions& pdf_backend_channel_options() {
  static CollectorChannelOptions options;
  return options;
}

// One channel per target, made on first use and kept for the process.
// Guarded by pdf_backend_channel_mutex().
std::map<std::string, std::shared_ptr<grpc::Channel>>& pdf_backend_channels() {
  static std::map<std::string, std::shared_ptr<grpc::Channel>> channels;
  return channels;
}

}  // namespace

void set_pdf_backend_channel_options(const CollectorChannelOptions& options) {
  const std::lock_guard<std::mutex> lock(pdf_backend_channel_mutex());
  pdf_backend_channel_options() = options;
}

std::optional<grpc_connectivity_state> pdf_backend_channel_state(const std::string& target) {
  const std::lock_guard<std::mutex> lock(pdf_backend_channel_mutex());
  const auto& channels = pdf_backend_channels();
  const auto it = channels.find(target);
  if (it == channels.end()) return std::nullopt;
  // false: report the state, do not ask an idle channel to connect.
  return it->second->GetState(false);
}

std::shared_ptr<grpc::Channel> pdf_backend_channel(const std::string& target) {
  const std::lock_guard<std::mutex> lock(pdf_backend_channel_mutex());
  auto& channels = pdf_backend_channels();
  auto it = channels.find(target);
  if (it != channels.end()) return it->second;
  // The collector channels' arguments: their message limit (a page raster
  // at model DPI must fit in one message) and their keepalive, so a backend
  // that went silent mid-render fails the page instead of holding it to its
  // ten-minute deadline.
  auto channel = grpc::CreateCustomChannel(
      target, grpc::InsecureChannelCredentials(),
      collector_channel_arguments(pdf_backend_channel_options()));
  channels.emplace(target, channel);
  return channel;
}

std::shared_ptr<PageSource> open_remote_pdf_document(
    std::shared_ptr<const std::string> bytes, const std::string& target,
    double render_dpi, SourceOpening opening, std::string precomputed_sha256) {
  auto source = std::make_shared<RemotePdfPageSource>(
      std::move(bytes), target, render_dpi, std::move(precomputed_sha256));
  if (opening == SourceOpening::kNow) static_cast<void>(source->page_count());
  return source;
}

}  // namespace grparse
