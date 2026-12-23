// The PDF backend a server is configured with, the channels to it, and the
// opening of a document on it (remote_page_source/).

#include "grparse/remote_page_source.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "grparse/document_parser_service.h"
#include "remote_page_source/page_source.h"

namespace grparse {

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
  auto source = std::make_shared<remote_pdf::RemotePdfPageSource>(
      std::move(bytes), target, render_dpi, std::move(precomputed_sha256));
  if (opening == SourceOpening::kNow) static_cast<void>(source->page_count());
  return source;
}

}  // namespace grparse
