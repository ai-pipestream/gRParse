#include "grparse/consensus_page_source.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

#include "grparse/document_assembly.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/remote_page_source.h"
#include "targets/sha256.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;

// Word stream of a page in emission order, folded for voting.
std::vector<std::string> page_words(const OcrPage& page) {
  std::vector<std::string> words;
  for (const auto& line : page.lines) {
    std::istringstream stream(line.text);
    std::string word;
    while (stream >> word) {
      words.push_back(fold_word(word));
    }
  }
  return words;
}

using BigramCounts = std::unordered_map<std::string, int>;

BigramCounts bigrams(const std::vector<std::string>& words) {
  BigramCounts counts;
  for (size_t i = 0; i + 1 < words.size(); ++i) {
    counts[words[i] + '\x1f' + words[i + 1]] += 1;
  }
  return counts;
}

// Share of the candidate's adjacent pairs that another leg also emits
// adjacently, averaged over the other legs.
double agreement(const BigramCounts& candidate,
                 const std::vector<const BigramCounts*>& others) {
  int total = 0;
  for (const auto& [pair, count] : candidate) total += count;
  if (total == 0 || others.empty()) return 0.0;
  double sum = 0.0;
  for (const BigramCounts* other : others) {
    int shared = 0;
    for (const auto& [pair, count] : candidate) {
      auto it = other->find(pair);
      if (it != other->end()) shared += std::min(count, it->second);
    }
    sum += static_cast<double>(shared) / total;
  }
  return sum / static_cast<double>(others.size());
}

// Adjacent pairs that read like running text: mid-sentence lowercase
// continuation, or a sentence end followed by a capital. Contributes a
// fifth of the vote throughout; with exactly two candidates the agreement
// score is symmetric, so this is what decides.
double continuity(const std::vector<std::string>& raw_words) {
  if (raw_words.size() < 2) return 0.0;
  int smooth = 0;
  for (size_t i = 0; i + 1 < raw_words.size(); ++i) {
    const std::string& prev = raw_words[i];
    const std::string& next = raw_words[i + 1];
    if (prev.empty() || next.empty()) continue;
    const char last = prev.back();
    const bool ends_sentence = last == '.' || last == '!' || last == '?';
    const bool starts_upper = std::isupper(static_cast<unsigned char>(next.front())) != 0;
    if ((!ends_sentence && !starts_upper) || (ends_sentence && starts_upper)) {
      ++smooth;
    }
  }
  return static_cast<double>(smooth) / static_cast<double>(raw_words.size() - 1);
}

std::vector<std::string> raw_words(const OcrPage& page) {
  std::vector<std::string> words;
  for (const auto& line : page.lines) {
    std::istringstream stream(line.text);
    std::string word;
    while (stream >> word) words.push_back(std::move(word));
  }
  return words;
}

// One word entry of a page stream: the line's text, an anchor point, and
// the word's codepoint offset within the stream (words joined by single
// spaces), the coordinate system the wire links use.
struct WordEntry {
  const OcrLine* line = nullptr;
  std::string folded;
  uint64_t utf_start = 0;
  uint32_t index = 0;
};

// The page's stream split into words (so a source with line-granularity
// cells still aligns word by word), each with its codepoint offset in the
// stream and the owning line as the geometric anchor.
std::vector<WordEntry> word_entries(const OcrPage& page) {
  std::vector<WordEntry> entries;
  entries.reserve(page.lines.size());
  uint64_t offset = 0;
  for (const auto& line : page.lines) {
    std::istringstream stream(line.text);
    std::string word;
    while (stream >> word) {
      WordEntry entry;
      entry.line = &line;
      entry.folded = fold_word(word);
      entry.utf_start = offset;
      entry.index = static_cast<uint32_t>(entries.size());
      offset += utf8_codepoint_count(word) + 1;
      entries.push_back(std::move(entry));
    }
  }
  return entries;
}

double anchor_distance(const OcrLine& a, const OcrLine& b) {
  if (a.polygon.empty() || b.polygon.empty()) return 1e18;
  const double dx = a.polygon.front().x - b.polygon.front().x;
  const double dy = a.polygon.front().y - b.polygon.front().y;
  return dx * dx + dy * dy;
}

// Aligns one non-winning candidate's word stream against the winner's:
// each winner word links to the candidate word with the same text at the
// nearest anchor, or to a different word at the same place (a text
// deviation, the correction sites), or to nothing (missing).
SourceReconciliation reconcile(const OcrPage& winner, const OcrPage& candidate,
                               std::string source, double weight,
                               double tolerance_px) {
  SourceReconciliation out;
  out.source = std::move(source);
  out.weight = weight;
  const auto winner_words = word_entries(winner);
  const auto candidate_words = word_entries(candidate);
  std::unordered_map<std::string, std::vector<const WordEntry*>> by_text;
  for (const auto& entry : candidate_words) {
    by_text[entry.folded].push_back(&entry);
  }
  std::vector<bool> used(candidate_words.size(), false);
  const double tolerance_sq = tolerance_px * tolerance_px;
  std::optional<uint32_t> previous;
  out.links.reserve(winner_words.size());
  for (const auto& word : winner_words) {
    ReconciliationLink link;
    link.consensus_index = word.index;
    link.consensus_utf_start = word.utf_start;
    const WordEntry* match = nullptr;
    auto candidates = by_text.find(word.folded);
    if (candidates != by_text.end()) {
      double best = 1e18;
      for (const WordEntry* entry : candidates->second) {
        if (used[entry->index]) continue;
        const double distance = anchor_distance(*word.line, *entry->line);
        if (distance < best) {
          best = distance;
          match = entry;
        }
      }
    }
    if (match == nullptr) {
      // Same place, different characters: the nearest unused word within
      // the tolerance radius.
      double best = tolerance_sq;
      for (const auto& entry : candidate_words) {
        if (used[entry.index]) continue;
        const double distance = anchor_distance(*word.line, *entry.line);
        if (distance <= best) {
          best = distance;
          match = &entry;
        }
      }
      if (match != nullptr) {
        link.text_deviation = true;
        ++out.text_deviations;
      }
    }
    if (match == nullptr) {
      ++out.missing;
    } else {
      used[match->index] = true;
      link.source_index = match->index;
      link.source_utf_start = match->utf_start;
      ++out.matched;
      // A break is a regression in the source's order. A forward jump is
      // an insertion on the source side, not a reordering.
      if (previous.has_value() && match->index <= *previous) {
        link.order_break = true;
        ++out.order_breaks;
      }
      previous = match->index;
    }
    out.links.push_back(std::move(link));
  }
  return out;
}

// A leg that keeps failing a page adds its full per-RPC deadline to every
// remaining page of the document. After this many consecutive per-page
// failures the leg is dropped from the vote for the rest of the document,
// the way a leg that failed Probe drops out at open.
constexpr int kCircuitBreakerFailures = 3;

// Trust thresholds for the vote's emission order. When every losing leg
// reconciles against the winner at least this completely and this
// monotonically, the winner's line order is the page's reading order and
// the fold keeps it (OcrPage::source_order_trusted) instead of re-deriving
// one geometrically. Numbers from eval/consensus/RESULTS-2026-09-04.md:
// pdf-two-column reconciles 0.998 matched with 1.6% order breaks and its
// voted order is truth-perfect (passes); pdf-form reconciles 91/91 matched
// with ~11% breaks (fails, so it falls back to geometry, which already
// scores 1.000 there).
constexpr double kTrustedMatchRateFloor = 0.95;
constexpr double kTrustedOrderBreakRateCeiling = 0.05;

bool reconciliation_supports_trust(const std::vector<SourceReconciliation>& legs) {
  return !legs.empty() && std::ranges::all_of(legs, [](const SourceReconciliation& rec) {
    const uint32_t seen = rec.matched + rec.missing;
    const double match_rate =
        seen == 0 ? 0.0 : static_cast<double>(rec.matched) / static_cast<double>(seen);
    const double break_rate = rec.matched == 0
                                  ? 1.0
                                  : static_cast<double>(rec.order_breaks) / static_cast<double>(rec.matched);
    return match_rate >= kTrustedMatchRateFloor && break_rate <= kTrustedOrderBreakRateCeiling;
  });
}

class ConsensusPdfPageSource final : public PageSource {
 public:
  ConsensusPdfPageSource(std::shared_ptr<const std::string> bytes,
                         const std::vector<std::string>& targets,
                         double render_dpi, std::string precomputed_sha256)
      : render_dpi_(render_dpi) {
    // Hash the PDF once for the whole consensus group instead of once per
    // leg, and not at all when the caller already did.
    const char* configured = std::getenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
    const bool handshake =
        configured == nullptr || std::string_view(configured) != "off";
    const std::string sha256 =
        (handshake && bytes != nullptr && !targets.empty())
            ? (precomputed_sha256.empty() ? targets::sha256_hex(*bytes)
                                          : std::move(precomputed_sha256))
            : std::string();
    // No backend call yet: every leg opens on first use, so the request's
    // deadline and cancel reach the opening Probes too.
    legs_.reserve(targets.size());
    for (const std::string& target : targets) {
      legs_.push_back({target, open_remote_pdf_document(bytes, target, render_dpi,
                                                        SourceOpening::kOnFirstUse,
                                                        sha256)});
    }
  }

  int page_count() const override {
    open();
    return pages_;
  }

  void set_deadline(std::chrono::system_clock::time_point deadline) override {
    for (auto& leg : legs_) leg.source->set_deadline(deadline);
  }

  void set_passwords(const DocumentPasswords& passwords) override {
    for (auto& leg : legs_) leg.source->set_passwords(passwords);
  }

  void cancel() override {
    for (auto& leg : legs_) leg.source->cancel();
  }

  std::optional<OcrPage> extract_digital_page(int page_number) const override {
    open();
    // Why each configured leg has no say on this page, by leg; empty for a
    // leg that answers. Filled as the page is read, and what the caller is
    // told when the page is decided by fewer backends than were configured.
    std::vector<std::string> absent = open_errors_;
    std::vector<const Entry*> active;
    active.reserve(sources_.size());
    for (const auto& entry : sources_) {
      if (page_number > entry.pages) {
        absent[entry.leg] = entry.target + " reads only " + std::to_string(entry.pages) +
                            (entry.pages == 1 ? " page" : " pages");
      } else if (leg_disabled(entry)) {
        absent[entry.leg] = entry.target + " was taken out of the vote";
      } else {
        active.push_back(&entry);
      }
    }

    struct PageSlot {
      std::optional<OcrPage> page;
      std::string engine;
      std::exception_ptr error;
    };
    std::vector<PageSlot> slots(active.size());
    const auto run_slot = [&](size_t index) {
      try {
        slots[index].page = active[index]->source->extract_digital_page(page_number);
        if (slots[index].page.has_value() && !slots[index].page->lines.empty()) {
          slots[index].engine = active[index]->source->backend_name();
        }
      } catch (...) {
        slots[index].error = std::current_exception();
      }
    };
    if (active.size() == 1) {
      run_slot(0);
    } else if (active.size() > 1) {
      std::vector<std::thread> workers;
      workers.reserve(active.size() - 1);
      for (size_t index = 1; index < active.size(); ++index) {
        workers.emplace_back(run_slot, index);
      }
      run_slot(0);
      for (auto& worker : workers) worker.join();
    }

    std::vector<OcrPage> candidates;
    std::vector<std::string> names;
    std::vector<std::string> engines;
    LegFailures failures;
    bool any_answered = false;
    for (size_t index = 0; index < active.size(); ++index) {
      const Entry& entry = *active[index];
      PageSlot& slot = slots[index];
      try {
        if (slot.error) std::rethrow_exception(slot.error);
        record_leg_success(entry);
        any_answered = true;
        if (slot.page.has_value() && !slot.page->lines.empty()) {
          candidates.push_back(std::move(*slot.page));
          names.push_back(entry.target);
          engines.push_back(std::move(slot.engine));
        }
      } catch (const InvalidDocument& error) {
        // A cancel is the request's, not the leg's: no other leg will
        // answer either, and the page must fail as cancelled.
        if (cancelled(error)) throw;
        failures.record(error);
        absent[entry.leg] = entry.target + " failed: " + error.what();
        // A backend that fails mid-document leaves this page's vote; the
        // healthy backends still read it. Consensus must never be less
        // dependable than the best configured backend. A leg that keeps
        // failing is dropped for the rest of the document so its deadline
        // never taxes the remaining pages.
        if (!record_leg_failure(entry)) {
          std::cerr << "consensus: page " << page_number << " skipped on "
                    << entry.target << ": " << error.what() << std::endl;
        }
      }
    }
    // Every leg that was asked failed: the page fails the way one backend
    // would, an outage as an outage rather than a bad document.
    if (!any_answered && failures.any()) failures.raise();
    note_page_vote(page_number, absent);
    if (candidates.empty()) return std::nullopt;
    if (candidates.size() == 1) return std::move(candidates.front());

    std::vector<std::vector<std::string>> raw;
    std::vector<BigramCounts> grams;
    std::vector<double> scores(candidates.size(), 0.0);
    raw.reserve(candidates.size());
    for (const auto& candidate : candidates) {
      raw.push_back(raw_words(candidate));
      grams.push_back(bigrams(page_words(candidate)));
    }
    size_t winner = 0;
    double best = -1.0;
    for (size_t i = 0; i < candidates.size(); ++i) {
      std::vector<const BigramCounts*> others;
      for (size_t j = 0; j < grams.size(); ++j) {
        if (j != i) others.push_back(&grams[j]);
      }
      scores[i] = 0.8 * agreement(grams[i], others) + 0.2 * continuity(raw[i]);
      // Ties keep the earlier target: the configured order is the priority.
      if (scores[i] > best + 1e-9) {
        best = scores[i];
        winner = i;
      }
    }

    // The vote's correlations ride along instead of being dropped: each
    // non-winning backend's stream aligns against the winner word by word,
    // in both directions, with deviations marked. Wire slot:
    // PageData.reconciliation.
    OcrPage page = std::move(candidates[winner]);
    // The printed rules are the page's own, whichever backend read them: a
    // winner whose engine reads no paths takes them from a leg that does.
    for (size_t i = 0; i < candidates.size() && page.printed_rules.rules.empty(); ++i) {
      if (i != winner) page.printed_rules = candidates[i].printed_rules;
    }
    const double tolerance_px = 3.0 * render_dpi_ / 72.0;
    for (size_t i = 0; i < candidates.size(); ++i) {
      if (i == winner) continue;
      page.reconciliation.push_back(reconcile(page, candidates[i], names[i],
                                              scores[i], tolerance_px));
    }
    // The winning half of the vote stays too: the winner's identity and
    // score, plus every leg that voted, so the assembled document can claim
    // the vote (the "protomolt" CollectorClaim) instead of discarding it.
    ConsensusVote vote;
    vote.winner = ConsensusVote::Leg{names[winner], engines[winner]};
    vote.winner_score = scores[winner];
    for (size_t i = 0; i < candidates.size(); ++i) {
      vote.legs.push_back(ConsensusVote::Leg{names[i], engines[i]});
    }
    page.vote = std::move(vote);
    // A clean vote (every leg nearly complete, nearly monotone) means the
    // winner's emission order is the reading order; the fold may skip its
    // geometric re-order. The early returns above never set this.
    page.source_order_trusted = reconciliation_supports_trust(page.reconciliation);
    return page;
  }

  // What the vote itself went without, then what each leg's backend said
  // about its own read of the page, in the configured order.
  //
  // The vote's own: the backends that are out of the whole document (could
  // not open it, or were taken out after repeated page failures) and a
  // disagreement on its page count, which name no page and are repeated for
  // every page so that whichever page is read first brings them; and this
  // page's mark when fewer backends decided it than were configured.
  //
  // A leg's warning stands whether or not the leg won the vote, and when
  // the leg had no page to vote with at all: it is that backend's account
  // of what it left out, and the page was decided with one voter reading
  // less than the others.
  std::vector<Warning> page_warnings(int page_number) const override {
    {
      const std::lock_guard<std::mutex> lock(open_mutex_);
      if (!opened_) return {};
    }
    std::vector<Warning> warnings;
    {
      const std::lock_guard<std::mutex> lock(notes_mutex_);
      warnings = document_warnings_;
      const auto undervoted = undervoted_pages_.find(page_number);
      if (undervoted != undervoted_pages_.end()) warnings.push_back(undervoted->second);
    }
    for (const Entry& entry : sources_) {
      for (Warning& warning : entry.source->page_warnings(page_number)) {
        warnings.push_back(std::move(warning));
      }
    }
    return warnings;
  }

  // The largest any backend states: which one renders is not known yet.
  uint64_t page_pixels(int page_number) const override {
    open();
    uint64_t largest = 0;
    for (const auto& entry : sources_) {
      if (page_number > entry.pages || leg_disabled(entry)) continue;
      largest = std::max(largest, entry.source->page_pixels(page_number));
    }
    return largest;
  }

  cv::Mat render_page(int page_number) const override {
    // Raster priority is the configured order, with the same failure
    // isolation as the text path: a dead first target must not fail a page
    // another backend can render.
    open();
    LegFailures failures;
    for (const auto& entry : sources_) {
      if (page_number > entry.pages || leg_disabled(entry)) continue;
      try {
        cv::Mat raster = entry.source->render_page(page_number);
        record_leg_success(entry);
        return raster;
      } catch (const InvalidDocument& error) {
        if (cancelled(error)) throw;
        failures.record(error);
        if (!record_leg_failure(entry)) {
          std::cerr << "consensus: render of page " << page_number
                    << " skipped on " << entry.target << ": " << error.what()
                    << std::endl;
        }
      }
    }
    if (failures.any()) failures.raise();
    throw InvalidDocument("no backend rendered the page");
  }

 private:
  static bool cancelled(const InvalidDocument& error) {
    const auto* unavailable = dynamic_cast<const PdfBackendUnavailable*>(&error);
    return unavailable != nullptr && unavailable->reason() == PdfBackendFailure::kCancelled;
  }

  // The failures of every leg asked for one thing, and what they add up to
  // when none answered: a cancel stays a cancel; legs that all failed for a
  // reason that is not the document's fault keep it (every deadline passed
  // is DEADLINE_EXCEEDED, and an outage, or a mix of transport failures,
  // is UNAVAILABLE); any leg that refused the document makes it the
  // document's fault, INVALID_ARGUMENT.
  class LegFailures {
   public:
    void record(const InvalidDocument& error) {
      last_error_ = error.what();
      const auto* unavailable = dynamic_cast<const PdfBackendUnavailable*>(&error);
      if (unavailable == nullptr) {
        refused_ = true;
      } else if (unavailable->reason() == PdfBackendFailure::kCancelled) {
        cancelled_ = true;
      } else if (!reason_.has_value()) {
        reason_ = unavailable->reason();
      } else if (*reason_ != unavailable->reason()) {
        reason_ = PdfBackendFailure::kUnavailable;
      }
    }

    bool any() const { return !last_error_.empty(); }

    [[noreturn]] void raise() const {
      if (cancelled_) throw PdfBackendUnavailable(last_error_, PdfBackendFailure::kCancelled);
      if (!refused_ && reason_.has_value()) throw PdfBackendUnavailable(last_error_, *reason_);
      throw InvalidDocument(last_error_);
    }

   private:
    std::string last_error_;
    bool refused_ = false;
    bool cancelled_ = false;
    std::optional<PdfBackendFailure> reason_;
  };

  struct Leg {
    std::string target;
    std::shared_ptr<PageSource> source;
  };

  // Opens every leg once, on first use: legs probe concurrently, and any leg
  // that cannot load the document leaves the vote while the others still read
  // it. Outcomes fold in configured leg order so error attribution and
  // page-count logging remain deterministic. When none loads, the open fails
  // the way LegFailures adds the legs up; a cancel fails it at once.
  void open() const {
    const std::lock_guard<std::mutex> lock(open_mutex_);
    if (open_failure_) std::rethrow_exception(open_failure_);
    if (opened_) return;
    try {
      struct OpenSlot {
        int pages = 0;
        std::exception_ptr error;
      };
      std::vector<OpenSlot> slots(legs_.size());
      const auto probe_leg = [&](size_t index) {
        try {
          slots[index].pages = legs_[index].source->page_count();
        } catch (...) {
          slots[index].error = std::current_exception();
        }
      };
      if (legs_.size() == 1) {
        probe_leg(0);
      } else if (legs_.size() > 1) {
        std::vector<std::thread> workers;
        workers.reserve(legs_.size() - 1);
        for (size_t index = 1; index < legs_.size(); ++index) {
          workers.emplace_back(probe_leg, index);
        }
        probe_leg(0);
        for (auto& worker : workers) worker.join();
      }

      LegFailures failures;
      // What the open leaves for the caller; kept only when the open as a
      // whole succeeds, since a document no leg could open fails instead.
      std::vector<Warning> warnings;
      open_errors_.assign(legs_.size(), std::string());
      for (size_t index = 0; index < legs_.size(); ++index) {
        const Leg& leg = legs_[index];
        OpenSlot& slot = slots[index];
        try {
          if (slot.error) std::rethrow_exception(slot.error);
          sources_.push_back({leg.target, leg.source, slot.pages, index});
        } catch (const InvalidDocument& error) {
          if (cancelled(error)) throw;
          failures.record(error);
          std::cerr << "consensus: dropping backend " << leg.target << ": "
                    << error.what() << std::endl;
          // The operator's line above is not the caller's: the vote the
          // caller configured runs without this backend on every page.
          open_errors_[index] = leg.target + " could not open the document";
          warnings.emplace_back(
              docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED,
              "consensus: backend " + leg.target +
                  " could not open the document and is out of the vote: " + error.what());
          record_consensus_event(ConsensusEvent::kLegOpenFailed);
        }
      }
      if (sources_.empty()) {
        if (failures.any()) failures.raise();
        throw InvalidDocument("no backend targets");
      }
      // Legs can disagree on the count (a repaired xref, an engine that
      // skips broken pages). The document is the longest reading; a page
      // past a leg's own count is simply not that leg's to vote on.
      bool counts_differ = false;
      std::string counts;
      for (const Entry& entry : sources_) {
        if (entry.pages != sources_.front().pages) {
          counts_differ = true;
          std::cerr << "consensus: backend " << entry.target << " reports "
                    << entry.pages << " pages, " << sources_.front().target
                    << " reports " << sources_.front().pages << std::endl;
        }
        counts += (counts.empty() ? "" : ", ") + entry.target + " reports " +
                  std::to_string(entry.pages);
        pages_ = std::max(pages_, entry.pages);
      }
      if (counts_differ) {
        warnings.emplace_back(
            docv1::WARNING_CODE_CONSENSUS_PAGE_COUNT_DISAGREEMENT,
            "consensus: the backends disagree on the page count: " + counts +
                "; the document is read as " + std::to_string(pages_) + " pages");
        record_consensus_event(ConsensusEvent::kPageCountDisagreement);
      }
      {
        const std::lock_guard<std::mutex> notes(notes_mutex_);
        document_warnings_ = std::move(warnings);
      }
      opened_ = true;
    } catch (...) {
      sources_.clear();
      open_failure_ = std::current_exception();
      throw;
    }
  }

  struct Entry {
    std::string target;
    std::shared_ptr<PageSource> source;
    int pages = 0;
    // The leg's place in the configured list (legs_).
    size_t leg = 0;
    // The vote runs through const PageSource handles, so the breaker state
    // is mutable: a consecutive per-page failure count, and the switch that
    // drops the leg for the rest of the document. Any page the leg serves
    // (text or raster) resets the count. Guarded by breaker_mutex_: render
    // workers call into one source from several threads at once.
    mutable int consecutive_failures = 0;
    mutable bool disabled = false;
  };

  bool leg_disabled(const Entry& entry) const {
    const std::lock_guard lock(breaker_mutex_);
    return entry.disabled;
  }

  void record_leg_success(const Entry& entry) const {
    const std::lock_guard lock(breaker_mutex_);
    entry.consecutive_failures = 0;
  }

  // Counts one page failure; returns true (and logs) when it drops the leg.
  // Dropping a leg is the caller's business as much as the operator's: from
  // here on the document is voted on without it.
  bool record_leg_failure(const Entry& entry) const {
    record_consensus_event(ConsensusEvent::kLegPageFailed);
    int failures = 0;
    {
      const std::lock_guard lock(breaker_mutex_);
      ++entry.consecutive_failures;
      if (entry.disabled || entry.consecutive_failures < kCircuitBreakerFailures) {
        return entry.disabled;
      }
      entry.disabled = true;
      failures = entry.consecutive_failures;
      std::cerr << "consensus: dropping backend " << entry.target << ": "
                << entry.consecutive_failures << " consecutive page failures"
                << std::endl;
    }
    record_consensus_event(ConsensusEvent::kLegDisabled);
    const std::lock_guard<std::mutex> notes(notes_mutex_);
    document_warnings_.emplace_back(
        docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED,
        "consensus: backend " + entry.target + " was taken out of the vote after " +
            std::to_string(failures) + " page failures in a row");
    return true;
  }

  // Marks the page as it was just read: decided by fewer backends than were
  // configured when any leg has a reason in `absent`, by all of them
  // otherwise (a second read of a page replaces the first read's mark). The
  // counter moves once per page, however often the page is read.
  void note_page_vote(int page_number, const std::vector<std::string>& absent) const {
    std::string reasons;
    size_t answered = 0;
    for (const std::string& reason : absent) {
      if (reason.empty()) {
        ++answered;
      } else {
        reasons += (reasons.empty() ? "" : "; ") + reason;
      }
    }
    const std::lock_guard<std::mutex> notes(notes_mutex_);
    if (answered == absent.size()) {
      undervoted_pages_.erase(page_number);
      return;
    }
    Warning warning =
        Warning(docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED,
                "consensus: page " + std::to_string(page_number) + " was read by " +
                    std::to_string(answered) + " of " + std::to_string(absent.size()) +
                    " configured backends" +
                    (answered == 1 ? ", so its text is one backend's reading, unvoted" : "") +
                    " (" + reasons + ")")
            .on_page(page_number);
    if (undervoted_pages_.insert_or_assign(page_number, std::move(warning)).second) {
      record_consensus_event(ConsensusEvent::kPageUndervoted);
    }
  }

  // Every configured leg, for set_deadline() and cancel(); fixed at
  // construction.
  std::vector<Leg> legs_;
  // The legs that loaded the document, filled once by open() under
  // open_mutex_ and read-only after.
  mutable std::mutex open_mutex_;
  mutable bool opened_ = false;
  mutable std::exception_ptr open_failure_;
  mutable std::vector<Entry> sources_;
  // By configured leg, why the leg could not open the document; empty for a
  // leg that did. Filled with sources_ and read-only after.
  mutable std::vector<std::string> open_errors_;
  mutable std::mutex breaker_mutex_;
  // What the vote went without, for page_warnings(). Pages are voted on
  // from several threads at once, so both are guarded by notes_mutex_,
  // which is only ever taken last.
  mutable std::mutex notes_mutex_;
  // About the whole document, in the order it happened: a backend that
  // could not open it, the backends disagreeing on its page count, a
  // backend taken out of the vote after repeated page failures.
  mutable std::vector<Warning> document_warnings_;
  // The pages decided by fewer backends than were configured.
  mutable std::map<int, Warning> undervoted_pages_;
  const double render_dpi_;
  mutable int pages_ = 0;
};

}  // namespace

// Folds a word the way the validated prototype normalizes: case-folded,
// curly quotes and long dashes straightened, soft hyphens and the
// noncharacters some engines use as hyphenation marks removed, and the
// common Latin ligatures expanded. Without this, ligature and hyphen
// artifacts depress bigram agreement.
//
// This is deliberately not full NFKC. The remaining delta is the rest of
// the compatibility block (superscripts and subscripts, fullwidth and
// halfwidth forms, composed accents, circled and squared forms, ...); the
// vote only needs the folds real PDF text layers actually disagree on,
// and every fold above is a plain compatibility expansion, so two words
// that full NFKC would keep distinct never collide here. simdutf has no
// case-folding API, so the small tables below are explicit.
std::string fold_word(const std::string& word) {
  std::string out;
  out.reserve(word.size());
  for (size_t i = 0; i < word.size();) {
    const unsigned char byte = static_cast<unsigned char>(word[i]);
    uint32_t code = byte;
    size_t length = 1;
    if ((byte & 0xE0) == 0xC0 && i + 1 < word.size()) {
      code = ((byte & 0x1F) << 6) | (word[i + 1] & 0x3F);
      length = 2;
    } else if ((byte & 0xF0) == 0xE0 && i + 2 < word.size()) {
      code = ((byte & 0x0F) << 12) | ((word[i + 1] & 0x3F) << 6) |
             (word[i + 2] & 0x3F);
      length = 3;
    } else if ((byte & 0xF8) == 0xF0 && i + 3 < word.size()) {
      length = 4;
    }
    i += length;
    switch (code) {
      case 0x00AD:  // soft hyphen
      case 0xFFFE:  // noncharacter hyphenation mark
      case 0xFFFF:
        continue;
      case 0x2018:
      case 0x2019:
        out.push_back('\'');
        continue;
      case 0x201C:
      case 0x201D:
        out.push_back('"');
        continue;
      case 0x2013:
      case 0x2014:
        out.push_back('-');
        continue;
      case 0xFB00:
        out += "ff";
        continue;
      case 0xFB01:
        out += "fi";
        continue;
      case 0xFB02:
        out += "fl";
        continue;
      case 0xFB03:
        out += "ffi";
        continue;
      case 0xFB04:
        out += "ffl";
        continue;
      case 0xFB05:
      case 0xFB06:
        out += "st";
        continue;
      default:
        break;
    }
    // Latin-1 uppercase to lowercase, the only non-ASCII case pairs the
    // vote needs (A-Z above is handled by tolower). Multiplication sign
    // stays as it is.
    if (length == 2 && code >= 0xC0 && code <= 0xDE && code != 0xD7) {
      out.push_back(static_cast<char>(0xC3));
      out.push_back(static_cast<char>(((code + 0x20) & 0x3F) | 0x80));
      continue;
    }
    if (length == 1) {
      out.push_back(static_cast<char>(std::tolower(byte)));
    } else {
      out.append(word, i - length, length);
    }
  }
  return out;
}

std::vector<std::string> split_backend_targets(const std::string& value) {
  std::vector<std::string> targets;
  std::istringstream stream(value);
  std::string target;
  while (std::getline(stream, target, ',')) {
    const auto begin = target.find_first_not_of(" \t");
    if (begin == std::string::npos) continue;
    const auto end = target.find_last_not_of(" \t");
    targets.push_back(target.substr(begin, end - begin + 1));
  }
  return targets;
}

std::shared_ptr<PageSource> open_consensus_pdf_document(
    std::shared_ptr<const std::string> bytes,
    const std::vector<std::string>& targets, double render_dpi,
    SourceOpening opening, std::string precomputed_sha256) {
  auto source = std::make_shared<ConsensusPdfPageSource>(std::move(bytes), targets,
                                                         render_dpi,
                                                         std::move(precomputed_sha256));
  if (opening == SourceOpening::kNow) static_cast<void>(source->page_count());
  return source;
}

}  // namespace grparse
