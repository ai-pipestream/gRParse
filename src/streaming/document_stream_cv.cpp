// The CV leg: its submission, its pages as they are recognized, and the PDF
// catalog those pages wait for.

#include "document_stream_reactor.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "grparse/collector_coordinator.h"
#include "grparse/confidence.h"
#include "grparse/document_assembly.h"
#include "grparse/document_collectors.h"
#include "grparse/pdf_catalog.h"
#include "grparse/prometheus_metrics.h"
#include "../model_pass_report.h"
#include "../parse_support.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// Submits the document to the in-process CV pipeline and wires its
// callbacks through the gate. Shared by the plain CV plan leg and by the
// pdf routing leg once the inspector's classification has named the pages
// needing OCR; a submission failure degrades like any CV failure.
void DocumentStreamReactor::submit_cv(std::shared_ptr<const std::string> bytes, bool pdf,
                                      PageScheduler::OcrTuning tuning) {
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    cv_started_ = std::chrono::steady_clock::now();
    cv_active_ = true;
    cv_tuning_ = tuning;
    // page_range keeps original page numbers, so the in-order emitter
    // starts at the span's first page rather than at 1.
    if (tuning.page_range.has_value() && next_page_ < tuning.page_range->first) {
      next_page_ = tuning.page_range->first;
    }
    // The CV pages of a PDF get its AcroForm widgets on their repair
    // event. The bytes are kept for that read, which starts once the
    // pages are recognized (on_scheduler_finish).
    if (pdf && form_widgets_deliverable(false)) form_widget_bytes_ = bytes;
    // Catalog families the CV path cannot read. Held until the inspector
    // has either lent its catalog or failed; a CV run with no inspector
    // starts the backend read before recognition is submitted, so the
    // catalog part is pending before any page can finish.
    if (pdf && pdf_catalog_backend_configured() && !inspector_catalog_.has_value()) {
      catalog_bytes_ = bytes;
    }
  }
  // Count the catalog part before the scheduler can finish: a fast CV
  // run, especially with the repair event off, can settle the stream in
  // the gap after submit and drop the catalog warnings and fields.
  start_backend_catalog_fetch();
  try {
    const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
    // No page goes out before ticket_ is set: a page needs this lock too, and
    // once it is written its credit goes back through the ticket.
    std::lock_guard<ReactorMutex> lock(mutex_);
    PageScheduler::Ticket ticket = scheduler_.submit(
        std::move(bytes), pdf, tuning,
        PageScheduler::Callbacks{
            [weak_gate](int total_pages) {
              with_reactor(weak_gate, [total_pages](DocumentStreamReactor& reactor) {
                reactor.on_document(total_pages);
              });
            },
            [weak_gate](int page_number, std::shared_ptr<const OcrPage> page) {
              PageScheduler::DeliveryResult result =
                  PageScheduler::DeliveryResult::kCancelled;
              with_reactor(weak_gate, [&](DocumentStreamReactor& reactor) {
                result = reactor.on_page(page_number, std::move(page));
              });
              return result;
            },
            [weak_gate](std::exception_ptr failure) {
              with_reactor(weak_gate, [&failure](DocumentStreamReactor& reactor) {
                reactor.on_scheduler_finish(std::move(failure));
              });
            }});
    at_step(StreamStep::kSubmitted);
    ticket_ = std::move(ticket);
    if (finish_requested_) cancel_ticket_locked();
    start_cv_deadline_watch_locked();
  } catch (...) {
    std::unique_lock<ReactorMutex> lock(mutex_);
    const grpc::Status status = status_from_exception(std::current_exception());
    record_collector_done_cv_locked(status);
    record_part_failure_locked(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, status);
    settle_part(lock);
    return;
  }
}

void DocumentStreamReactor::record_collector_done_cv_locked(const grpc::Status& status) {
  if (!cv_active_ || cv_recorded_) return;
  cv_recorded_ = true;
  const auto elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - cv_started_)
          .count());
  record_collector_call(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                        collector_call_status_for(status.ok(), status.error_code()),
                        elapsed_ns, assembly_warnings_.size());
}

// Raster CV ignores OcrTuning.deadline, so a watcher cancels the ticket
// when document_timeout (or the call deadline) passes, the same cut
// unary CvCollector applies while it waits for pages.
void DocumentStreamReactor::start_cv_deadline_watch_locked() {
  if (inbound_deadline_ == kNoCollectorDeadline || cv_deadline_watch_.joinable()) return;
  const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
  const CollectorDeadline deadline = inbound_deadline_;
  cv_deadline_watch_ = std::jthread([weak_gate, deadline](std::stop_token stop) {
    while (!stop.stop_requested()) {
      if (std::chrono::system_clock::now() >= deadline) {
        with_reactor(weak_gate, [](DocumentStreamReactor& reactor) {
          std::lock_guard<ReactorMutex> lock(reactor.mutex_);
          if (reactor.cv_active_) reactor.cancel_ticket_locked();
        });
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  });
}

void DocumentStreamReactor::stop_cv_deadline_watch() {
  if (!cv_deadline_watch_.joinable()) return;
  cv_deadline_watch_.request_stop();
  // The watcher can be the thread that drops the last pin and destroys
  // this reactor; joining ourselves would deadlock.
  if (cv_deadline_watch_.get_id() == std::this_thread::get_id()) {
    cv_deadline_watch_.detach();
    return;
  }
  cv_deadline_watch_.join();
}

// The scheduler counts the pages it will deliver; pages the inspector
// already streamed come before them.
void DocumentStreamReactor::on_document(int total_pages) {
  std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
  std::lock_guard<ReactorMutex> lock(mutex_);
  total_pages_ = (next_page_ - 1) + total_pages;
}

PageScheduler::DeliveryResult DocumentStreamReactor::on_page(int page_number,
                                                             std::shared_ptr<const OcrPage> page) {
  // Drain and enqueue stay under assembly_mutex_ together: two assembly
  // workers can finish pages out of order, and releasing the lock between
  // the drain and the enqueue would let a later page reach events_ first.
  std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_) return PageScheduler::DeliveryResult::kCancelled;
    if (buffered_pages_ >= maximum_buffered_pages_) {
      completed_pages_.clear();
      if (write_in_flight_ && !events_.empty()) {
        events_.erase(std::next(events_.begin()), events_.end());
        buffered_pages_ = events_.front()->scheduler_credit ? 1 : 0;
      } else {
        events_.clear();
        buffered_pages_ = 0;
      }
      request_finish_locked(grpc::Status(
          grpc::StatusCode::RESOURCE_EXHAUSTED,
          "client did not consume page events within the bounded stream buffer"));
      return PageScheduler::DeliveryResult::kCancelled;
    }
    ++buffered_pages_;
  }
  completed_pages_.emplace(page_number, std::move(page));
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (catalog_awaited_locked()) return PageScheduler::DeliveryResult::kAccepted;
  }
  drain_ready_cv_pages();
  std::lock_guard<ReactorMutex> lock(mutex_);
  if (client_cancelled_ || finish_requested_) {
    return PageScheduler::DeliveryResult::kCancelled;
  }
  return PageScheduler::DeliveryResult::kAccepted;
}

// Assembles every consecutive completed CV page into events_. Caller
// holds assembly_mutex_.
void DocumentStreamReactor::drain_ready_cv_pages() {
  std::vector<std::unique_ptr<Event>> ready;
  std::vector<Warning> page_warnings;
  while (true) {
    auto page_it = completed_pages_.find(next_page_);
    if (page_it == completed_pages_.end()) break;
    auto event = std::make_unique<Event>();
    append_page_data(*page_it->second, next_page_, &assembly_cursor_,
                     event->message.mutable_page(), &page_warnings);
    std::vector<const PdfCatalog*> catalogs;
    {
      std::lock_guard<ReactorMutex> catalog_lock(mutex_);
      catalogs = catalogs_locked();
      if (std::ranges::none_of(catalogs, [this](const PdfCatalog* catalog) {
            return catalog->pages.contains(next_page_);
          })) {
        pages_before_catalog_.push_back(next_page_);
      }
    }
    for (const PdfCatalog* catalog : catalogs) {
      apply_pdf_catalog_to_page(*catalog, event->message.mutable_page());
    }
    pass_demand_.note(*page_it->second);
    page_scores_.push_back(page_confidence(*page_it->second, next_page_));
    fold_locked(event->message.page());
    fold_has_cv_ = true;
    collect_header_heights(event->message.page(), &header_heights_);
    completed_pages_.erase(page_it);
    event->scheduler_credit = true;
    ready.push_back(std::move(event));
    ++next_page_;
  }
  std::lock_guard<ReactorMutex> lock(mutex_);
  if (client_cancelled_ || finish_requested_) return;
  for (Warning& warning : page_warnings) assembly_warnings_.push_back(std::move(warning));
  for (auto& event : ready) {
    event->message.set_document_id(document_id_);
    event->message.set_total_pages(total_pages_);
    events_.push_back(std::move(event));
  }
  pump_locked();
}

// Recognition is over. While the backend's catalog is still to come, the pages
// wait for it, and once every page was read, so does the end of the CV part
// (on_catalog_done). A failure has nothing to wait for.
void DocumentStreamReactor::on_scheduler_finish(std::exception_ptr failure) {
  grpc::Status status = status_from_exception(std::move(failure));
  at_step(StreamStep::kRecognized);
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    // Unary CvCollector fails the CV leg when document_timeout (or the
    // call deadline) passes, even if the scheduler later finishes. Raster
    // sources ignore tuning.deadline, so the stream applies the same cut. It
    // is applied here: what the catalog takes beyond that is not recognition's.
    if (inbound_deadline_ != kNoCollectorDeadline &&
        std::chrono::system_clock::now() >= inbound_deadline_) {
      status = grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                            "document deadline exceeded before every page was read");
    }
    if (status.ok() && !finish_requested_ && catalog_awaited_locked()) {
      cv_end_waits_ = true;
      at_step(StreamStep::kWaiting);
      return;
    }
  }
  settle_cv(std::move(status));
}

// The end of the CV part: recognition failed with `status`, or every page was
// read and none waits for the catalog any more.
void DocumentStreamReactor::settle_cv(grpc::Status status) {
  std::unique_lock<AssemblyMutex> assembly(assembly_mutex_);
  std::unique_lock<ReactorMutex> lock(mutex_);
  if (finish_requested_) {
    record_collector_done_cv_locked(
        grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
    return;
  }
  if (status.ok() && (next_page_ != total_pages_ + 1 || !completed_pages_.empty())) {
    status = grpc::Status(grpc::StatusCode::INTERNAL,
                          "scheduler completed before every page was assembled");
  }
  if (status.ok()) {
    // A pass this deployment runs without is said once for the document,
    // on the complete event, now that every page has shown what it held.
    for (Warning& warning :
         disabled_pass_warnings(scheduler_.model_passes(), cv_tuning_, pass_demand_)) {
      assembly_warnings_.push_back(std::move(warning));
    }
  }
  // The last part to settle folds the document under assembly_mutex_.
  assembly.unlock();
  record_collector_done_cv_locked(status);
  if (!status.ok()) {
    record_part_failure_locked(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, status);
    settle_part(lock);
    return;
  }
  ++succeeded_parts_;
  lock.unlock();
  start_cv_post_leg();
  lock.lock();
  settle_part(lock);
}

// Asks the PDF backend for catalog families the CV path cannot read.
// Starts once we know pdf-inspector will not lend them: no inspector on
// this stream, the inspector already failed, or an early CV start whose
// inspector then failed. The inspector still in flight holds the bytes
// until release_inspector_hold decides.
//
// The read is queued under the lock, so pages wait for an answer, and the
// stream counts one more part, only when one is on its way. A read that
// the full queue refuses is a warning on the complete event. It has the
// document's time, like the collectors: document_timeout ends it as well.
void DocumentStreamReactor::start_backend_catalog_fetch() {
  std::shared_ptr<const std::string> bytes;
  std::lock_guard<ReactorMutex> lock(mutex_);
  if (client_cancelled_ || finish_requested_) return;
  if (catalog_fetch_started_ || inspector_waiting_ || inspector_catalog_.has_value() ||
      catalog_bytes_ == nullptr) {
    return;
  }
  bytes = std::exchange(catalog_bytes_, nullptr);
  const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
  const CollectorDeadline deadline = inbound_deadline_;
  std::string refused;
  try {
    catalog_fetch_started_ = executor_.submit([weak_gate, bytes, deadline] {
      PdfCatalogAnswer answer;
      try {
        answer = fetch_pdf_catalog_from_backend(*bytes, deadline, {}, leg_cancelled(weak_gate));
      } catch (const std::exception& error) {
        answer.warnings.emplace_back(pipestream::document::v1::WARNING_CODE_UNSPECIFIED,
                                     std::string("PDF catalog not read: ") + error.what());
      }
      with_reactor(weak_gate, [&answer](DocumentStreamReactor& reactor) {
        reactor.on_catalog_done(std::move(answer));
      });
    });
    if (catalog_fetch_started_) {
      ++pending_parts_;
      return;
    }
    refused = "the stream worker queue is full (GRPARSE_STREAM_QUEUE)";
  } catch (const std::exception& error) {
    refused = error.what();
  }
  catalog_answer_.emplace().warnings.emplace_back(
      pipestream::document::v1::WARNING_CODE_UNSPECIFIED, "PDF catalog not read: " + refused);
}

// The backend's catalog is here, or the reason why not: the pages that
// waited for it go out, and the catalog's own part settles. Settling comes
// after assembly_mutex_ is let go, because the last part to settle folds the
// document under it.
void DocumentStreamReactor::on_catalog_done(PdfCatalogAnswer answer) {
  bool cv_ends = false;
  {
    std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return;
      drop_links_of_streamed_pages_locked(&answer.catalog);
      catalog_answer_ = std::move(answer);
    }
    at_step(StreamStep::kAnswered);
    drain_ready_cv_pages();
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    cv_ends = std::exchange(cv_end_waits_, false);
  }
  if (cv_ends) settle_cv(grpc::Status::OK);
  std::unique_lock<ReactorMutex> lock(mutex_);
  if (client_cancelled_ || finish_requested_) return;
  settle_part(lock);
}

// What is known by now of the file's pages, each account to fill in what those
// before it leave open. The inspector's document says all there is. Until it is
// there, and when it never comes, there are the backend that stands in for it
// and what the inspector said before it went on to read. None of them changes
// once it is there, so they can be read after the lock is let go.
std::vector<const PdfCatalog*> DocumentStreamReactor::catalogs_locked() const {
  if (inspector_catalog_.has_value()) return {&*inspector_catalog_};
  std::vector<const PdfCatalog*> catalogs;
  if (catalog_answer_.has_value() && catalog_answer_->answered) {
    catalogs.push_back(&catalog_answer_->catalog);
  }
  if (early_catalog_.has_value()) catalogs.push_back(&*early_catalog_);
  return catalogs;
}

// True while a backend catalog read is in flight and pdf-inspector is
// not the catalog source. CV pages wait so their events can carry the
// answer. An inspector still in flight does not hold pages: the early
// OCR route must emit the first CV page before the trailer.
bool DocumentStreamReactor::catalog_awaited_locked() const {
  return catalog_fetch_started_ && !catalog_answer_.has_value() &&
         !inspector_catalog_.has_value() && !inspector_waiting_;
}

}  // namespace grparse::streaming
