#include "page_source.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "grparse/remote_page_source.h"
#include "../targets/sha256.h"

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

constexpr double kPdfUserSpaceDpi = 72.0;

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

}  // namespace

RemotePdfPageSource::RemotePdfPageSource(std::shared_ptr<const std::string> bytes,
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

std::string RemotePdfPageSource::backend_name() const {
  open();
  return backend_name_;
}

int RemotePdfPageSource::page_count() const {
  open();
  return pages_;
}

uint64_t RemotePdfPageSource::page_pixels(int page_number) const {
  open();
  const auto found = page_pixels_.find(page_number);
  return found == page_pixels_.end() ? 0 : found->second;
}

void RemotePdfPageSource::set_passwords(const DocumentPasswords& passwords) {
  const std::lock_guard<std::mutex> lock(open_mutex_);
  candidates_ = passwords;
}

void RemotePdfPageSource::set_deadline(std::chrono::system_clock::time_point deadline) {
  const std::lock_guard<std::mutex> lock(calls_mutex_);
  deadline_ = deadline;
}

void RemotePdfPageSource::cancel() {
  const std::lock_guard<std::mutex> lock(calls_mutex_);
  cancelled_ = true;
  for (grpc::ClientContext* context : calls_) context->TryCancel();
}

// The opening call, made once on first use rather than in the
// constructor, so a caller can tie the source to its request
// (set_deadline(), cancel()) before any backend call: the open then
// honors the request's deadline and cancellation like every later call.
// A failed open is remembered and every later use fails the same way.
void RemotePdfPageSource::open() const {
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

void RemotePdfPageSource::probe() const {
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
pdfv1::ProbeResponse RemotePdfPageSource::open_with(const std::string* password) const {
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
void RemotePdfPageSource::keep_page_pixels(const pdfv1::ParseHeader& header) const {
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
pdfv1::ParseHeader RemotePdfPageSource::start_session(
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
void RemotePdfPageSource::retire(std::shared_ptr<ParseStreamSession> session) const {
  if (session == nullptr) return;
  {
    const std::lock_guard<std::mutex> lock(calls_mutex_);
    calls_.erase(session->context());
  }
  session.reset();
}

void RemotePdfPageSource::release_session() const {
  std::shared_ptr<ParseStreamSession> session;
  {
    const std::lock_guard<std::mutex> lock(session_mutex_);
    session = std::move(session_);
  }
  retire(std::move(session));
}

// The live session, opened afresh (one more upload) when the last one
// ended, so one lost stream does not fail the rest of the document.
std::shared_ptr<ParseStreamSession> RemotePdfPageSource::current_session() const {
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
void RemotePdfPageSource::check_outcome(const pdfv1::RequestDone& done, const std::string& what) {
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
StreamAnswer RemotePdfPageSource::stream_call(pdfv1::ParseStreamRequest request,
                                              std::chrono::seconds budget,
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

bool RemotePdfPageSource::password_status(pdfv1::LoadStatus status) {
  return status == pdfv1::LOAD_STATUS_PASSWORD_REQUIRED ||
         status == pdfv1::LOAD_STATUS_PASSWORD_INCORRECT;
}

void RemotePdfPageSource::check_page(int page_number) const {
  open();
  if (page_number < 1 || page_number > pages_) {
    throw InvalidDocument("PDF page number is out of range");
  }
}

}  // namespace grparse::remote_pdf
