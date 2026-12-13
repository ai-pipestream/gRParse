// Exercises the consensus page source against in-process fake backends
// with differing word orders: the bigram vote must return the majority
// order no matter where the scrambled backend is in the target list, a
// backend that cannot load the document must drop out of the vote, and
// target splitting must trim.
#include <chrono>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include <set>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/consensus_page_source.h"
#include "grparse/document_assembly.h"
#include "grparse/in_memory_document.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/remote_page_source.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"
#include "support/unary_parse_stream.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr double kPageWidthPts = 612.0;
constexpr double kPageHeightPts = 792.0;

// One page per entry, cells the words handed to the constructor, one word
// per cell, laid out left to right with uniform line-height boxes. Parse
// fails chosen pages with an RPC error, Render fails wholesale, and both
// count their calls so the tests can assert exactly what was dialed. The
// source's ParseStream reaches them through UnaryParseStreamBackend: an
// open is one Probe, each page's text one Parse, each raster one Render.
class FakeBackend final : public grparse_test::UnaryParseStreamBackend {
 public:
  FakeBackend(std::string name, std::vector<std::vector<std::string>> pages,
              bool loads)
      : name_(std::move(name)), pages_(std::move(pages)), loads_(loads) {}

  // Zero-based pages whose Parse answers with an RPC error.
  std::set<uint32_t> parse_fail_pages;
  bool fail_render = false;
  // Answers Render with a raster whose pixels are short of height * stride.
  bool short_raster = false;
  std::function<void()> on_probe;
  std::function<void()> on_parse;
  int probe_calls = 0;
  int parse_calls = 0;
  int render_calls = 0;

  grpc::Status Probe(grpc::ServerContext*, const pdfv1::ProbeRequest*,
                     pdfv1::ProbeResponse* response) override {
    ++probe_calls;
    if (on_probe) on_probe();
    auto* caps = response->mutable_capabilities();
    caps->set_backend_name(name_);
    caps->set_engine_version("test");
    if (!loads_) {
      caps->set_load_status(pdfv1::LOAD_STATUS_CORRUPT);
      return grpc::Status::OK;
    }
    caps->set_load_status(pdfv1::LOAD_STATUS_OK);
    caps->set_page_count(static_cast<uint32_t>(pages_.size()));
    return grpc::Status::OK;
  }

  grpc::Status Parse(grpc::ServerContext*, const pdfv1::ParseRequest* request,
                     grpc::ServerWriter<pdfv1::ParseResponse>* writer) override {
    ++parse_calls;
    if (on_parse) on_parse();
    const uint32_t page_index = request->pages().begin();
    if (parse_fail_pages.contains(page_index)) {
      return grpc::Status(grpc::StatusCode::INTERNAL,
                          "injected parse failure");
    }
    pdfv1::ParseResponse header;
    auto* caps = header.mutable_header()->mutable_capabilities();
    caps->set_load_status(pdfv1::LOAD_STATUS_OK);
    caps->set_page_count(static_cast<uint32_t>(pages_.size()));
    for (uint32_t i = 0; i < pages_.size(); ++i) {
      auto* info = header.mutable_header()->add_pages();
      info->set_page_index(i);
      info->set_width_pts(kPageWidthPts);
      info->set_height_pts(kPageHeightPts);
    }
    writer->Write(header);

    pdfv1::ParseResponse page;
    auto* chunk = page.mutable_page();
    chunk->set_page_index(page_index);
    // The 12 words at 40 points a step all fit on the 612-point page; a
    // cell placed wholly off the page is not read as a line.
    double x = 72.0;
    for (const auto& word : pages_[page_index]) {
      auto* cell = chunk->add_text_cells();
      cell->set_text(word);
      cell->mutable_bbox()->set_x0(x);
      cell->mutable_bbox()->set_y0(700.0);
      cell->mutable_bbox()->set_x1(x + 30.0);
      cell->mutable_bbox()->set_y1(712.0);
      x += 40.0;
    }
    writer->Write(page);
    return grpc::Status::OK;
  }

  grpc::Status Render(grpc::ServerContext*, const pdfv1::RenderRequest* request,
                      grpc::ServerWriter<pdfv1::RenderResponse>* writer) override {
    ++render_calls;
    if (fail_render) {
      return grpc::Status(grpc::StatusCode::INTERNAL,
                          "injected render failure");
    }
    pdfv1::RenderResponse msg;
    auto* raster = msg.mutable_raster();
    raster->set_page_index(request->pages().begin());
    raster->set_width_px(10);
    raster->set_height_px(10);
    raster->set_stride_bytes(30);
    raster->set_pixel_format(pdfv1::PIXEL_FORMAT_BGR8);
    raster->set_dpi(request->dpi());
    raster->set_pixels(std::string(short_raster ? 290 : 300, '\x7f'));
    writer->Write(msg);
    return grpc::Status::OK;
  }

 private:
  std::string name_;
  std::vector<std::vector<std::string>> pages_;
  bool loads_;
};

struct Server {
  std::unique_ptr<FakeBackend> service;
  std::unique_ptr<grpc::Server> server;
  std::string target;
};

Server start(std::string name, std::vector<std::vector<std::string>> pages,
             bool loads) {
  Server out;
  out.service = std::make_unique<FakeBackend>(std::move(name),
                                              std::move(pages), loads);
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(out.service.get());
  out.server = builder.BuildAndStart();
  require(out.server != nullptr && port != 0, "fake backend started");
  out.service->serve_stream_on(*out.server);
  out.target = "127.0.0.1:" + std::to_string(port);
  return out;
}

std::string joined_text(const grparse::OcrPage& page) {
  std::string text;
  for (const auto& line : page.lines) {
    if (!text.empty()) text += " ";
    text += line.text;
  }
  return text;
}

// The PdfBackendUnavailable reason `call` fails with; nullopt when it
// fails another way or not at all.
template <typename Call>
std::optional<grparse::PdfBackendFailure> failure_reason(Call call) {
  try {
    call();
  } catch (const grparse::PdfBackendUnavailable& error) {
    return error.reason();
  } catch (const std::exception&) {
  }
  return std::nullopt;
}

// The warnings among `warnings` that carry `code`.
std::vector<grparse::Warning> coded(const std::vector<grparse::Warning>& warnings,
                                    docv1::WarningCode code) {
  std::vector<grparse::Warning> out;
  for (const grparse::Warning& warning : warnings) {
    if (warning.code == code) out.push_back(warning);
  }
  return out;
}

uint64_t counted(grparse::ConsensusEvent event) {
  return grparse::pipeline_telemetry().consensus_events(event);
}

const std::vector<std::vector<std::string>> kStory = {
    {"The", "survey", "team", "returned"},
    {"the", "equipment", "on", "time"},
    {"and", "in", "good", "condition"},
    {"before", "the", "afternoon", "deadline"},
};

// Three backends are configured for the vote and two cannot open the
// document. Every page is then the survivor's reading with no vote behind
// it, and the caller must hear both things typed: which backends are out,
// and that the page was not decided by the vote it asked for.
void verify_legs_dropped_at_open_reach_the_caller() {
  Server survivor = start("survivor", kStory, true);
  Server broken_a = start("broken-a", {}, false);
  Server broken_b = start("broken-b", {}, false);
  const auto bytes = std::make_shared<const std::string>("%PDF-fake");
  grparse::reset_pipeline_telemetry();

  const auto source = grparse::open_consensus_pdf_document(
      bytes, {broken_a.target, survivor.target, broken_b.target}, 144.0);
  // Known from the open on, before any page's text is asked for: a caller
  // that only renders (forced recognition) hears it as well.
  const auto at_open =
      coded(source->page_warnings(1), docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED);
  require_equal(at_open.size(), size_t{2},
                "each backend that could not open the document is named");
  require(at_open[0].message.contains(broken_a.target) &&
              at_open[1].message.contains(broken_b.target),
          "in the configured order, by target: " + at_open[0].message);
  require(!at_open[0].page_no.has_value() && !at_open[1].page_no.has_value(),
          "a backend out of the whole document names no page");
  require(coded(source->page_warnings(1), docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED).empty(),
          "no page is undervoted before it is read");

  const auto page = source->extract_digital_page(1);
  require(page.has_value() && joined_text(*page) == "The survey team returned" &&
              !page->vote.has_value(),
          "the page is the surviving backend's reading, unvoted");
  const auto undervoted =
      coded(source->page_warnings(1), docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED);
  require_equal(undervoted.size(), size_t{1}, "the unvoted page is marked");
  require(undervoted[0].page_no == 1 && undervoted[0].message.contains("1 of 3") &&
              undervoted[0].message.contains(broken_a.target) &&
              undervoted[0].message.contains(broken_b.target),
          "with its page, the count, and the backends it went without: " +
              undervoted[0].message);
  require(coded(source->page_warnings(2), docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED).empty(),
          "a page not read yet is not marked");

  require_equal(counted(grparse::ConsensusEvent::kLegOpenFailed), uint64_t{2},
                "both failed opens are counted");
  require_equal(counted(grparse::ConsensusEvent::kPageUndervoted), uint64_t{1},
                "the undervoted page is counted");
}

// A backend that fails one page's read leaves that page's vote: the page is
// marked with the backend and its error, the pages it did vote on are not,
// and one failure takes no backend out of the document.
void verify_a_failed_page_vote_reaches_the_caller() {
  Server flaky = start("flaky", kStory, true);
  Server replica_a = start("replica-a", kStory, true);
  Server replica_b = start("replica-b", kStory, true);
  flaky.service->parse_fail_pages = {1};  // zero-based: document page 2
  const auto bytes = std::make_shared<const std::string>("%PDF-fake");
  grparse::reset_pipeline_telemetry();

  const auto source = grparse::open_consensus_pdf_document(
      bytes, {flaky.target, replica_a.target, replica_b.target}, 144.0);
  require(source->extract_digital_page(1).has_value() && source->page_warnings(1).empty(),
          "a page every backend read raises nothing");
  require(source->extract_digital_page(2).has_value(), "the healthy backends read page two");
  const auto warnings = source->page_warnings(2);
  require_equal(warnings.size(), size_t{1}, "the page the backend missed has one warning");
  require(warnings[0].code == docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED &&
              warnings[0].page_no == 2,
          "typed WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED on page two, got " +
              docv1::WarningCode_Name(warnings[0].code));
  require(warnings[0].message.contains("2 of 3") && warnings[0].message.contains(flaky.target) &&
              warnings[0].message.contains("injected parse failure"),
          "naming the count, the backend and its error: " + warnings[0].message);
  require(source->extract_digital_page(3).has_value() && source->page_warnings(3).empty(),
          "the next page, read by all three, raises nothing");

  require_equal(counted(grparse::ConsensusEvent::kLegPageFailed), uint64_t{1},
                "the failed page read is counted");
  require_equal(counted(grparse::ConsensusEvent::kPageUndervoted), uint64_t{1},
                "and so is the undervoted page");
  require_equal(counted(grparse::ConsensusEvent::kLegDisabled), uint64_t{0},
                "one failure takes no backend out");
}

// Three page failures in a row take the backend out of the document. From
// then on the caller is told the backend is out (once it has happened, not
// before), and every later page is marked as decided without it.
void verify_a_backend_taken_out_of_the_vote_reaches_the_caller() {
  Server tripping = start("tripping", kStory, true);
  Server steady_a = start("steady-a", kStory, true);
  Server steady_b = start("steady-b", kStory, true);
  tripping.service->parse_fail_pages = {0, 1, 2};
  const auto bytes = std::make_shared<const std::string>("%PDF-fake");
  grparse::reset_pipeline_telemetry();

  const auto source = grparse::open_consensus_pdf_document(
      bytes, {tripping.target, steady_a.target, steady_b.target}, 144.0);
  for (int page_number = 1; page_number <= 2; ++page_number) {
    require(source->extract_digital_page(page_number).has_value(), "the vote carries the page");
    const auto warnings = source->page_warnings(page_number);
    require(warnings.size() == 1 &&
                warnings[0].code == docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED &&
                warnings[0].page_no == page_number,
            "before the third failure only the page is marked");
  }
  require(source->extract_digital_page(3).has_value(), "the vote carries page three");
  const auto out = coded(source->page_warnings(3), docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED);
  require_equal(out.size(), size_t{1}, "the third failure in a row takes the backend out");
  require(out[0].message.contains(tripping.target) && !out[0].page_no.has_value(),
          "the warning names the backend and no page: " + out[0].message);

  require(source->extract_digital_page(4).has_value(), "page four is read without it");
  require(tripping.service->parse_calls == 3, "the backend is not dialed again");
  const auto fourth = source->page_warnings(4);
  const auto undervoted = coded(fourth, docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED);
  require(undervoted.size() == 1 && undervoted[0].page_no == 4 &&
              undervoted[0].message.contains(tripping.target),
          "a page read after the backend left is marked too");
  require(coded(fourth, docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED) == out,
          "and still says, in the same words, which backend is out");

  require_equal(counted(grparse::ConsensusEvent::kLegPageFailed), uint64_t{3},
                "three failed page reads");
  require_equal(counted(grparse::ConsensusEvent::kLegDisabled), uint64_t{1},
                "one backend taken out");
  require_equal(counted(grparse::ConsensusEvent::kPageUndervoted), uint64_t{4},
                "four undervoted pages");
}

// Backends that disagree on the page count: said once for the document,
// with each count, and a page past the shorter backend's end is marked as
// decided without it.
void verify_a_page_count_disagreement_reaches_the_caller() {
  Server short_leg = start("short", {kStory[0], kStory[1]}, true);
  Server long_a = start("long-a", kStory, true);
  Server long_b = start("long-b", kStory, true);
  const auto bytes = std::make_shared<const std::string>("%PDF-fake");
  grparse::reset_pipeline_telemetry();

  const auto source = grparse::open_consensus_pdf_document(
      bytes, {short_leg.target, long_a.target, long_b.target}, 144.0);
  require(source->extract_digital_page(1).has_value(), "page one is read by all three");
  const auto first = source->page_warnings(1);
  require_equal(first.size(), size_t{1}, "the disagreement is the only warning on page one");
  require(first[0].code == docv1::WARNING_CODE_CONSENSUS_PAGE_COUNT_DISAGREEMENT &&
              !first[0].page_no.has_value(),
          "typed WARNING_CODE_CONSENSUS_PAGE_COUNT_DISAGREEMENT, about the document");
  require(first[0].message.contains(short_leg.target + " reports 2") &&
              first[0].message.contains(long_a.target + " reports 4"),
          "each backend's count is said: " + first[0].message);

  require(source->extract_digital_page(3).has_value(), "page three is read by the longer two");
  const auto undervoted =
      coded(source->page_warnings(3), docv1::WARNING_CODE_CONSENSUS_PAGE_UNDERVOTED);
  require(undervoted.size() == 1 && undervoted[0].page_no == 3 &&
              undervoted[0].message.contains(short_leg.target),
          "a page past the shorter backend's end is decided without it");

  require_equal(counted(grparse::ConsensusEvent::kPageCountDisagreement), uint64_t{1},
                "the disagreement is counted once for the document");
  require_equal(counted(grparse::ConsensusEvent::kLegPageFailed), uint64_t{0},
                "a page past a backend's end is not a failure of that backend");
}

}  // namespace

int main() {
  verify_legs_dropped_at_open_reach_the_caller();
  verify_a_failed_page_vote_reaches_the_caller();
  verify_a_backend_taken_out_of_the_vote_reaches_the_caller();
  verify_a_page_count_disagreement_reaches_the_caller();

  const std::vector<std::string> reading = {
      "The", "survey", "team", "returned", "the", "equipment",
      "on", "time", "and", "in", "good", "condition."};
  std::vector<std::string> scrambled = reading;
  for (size_t i = 0; i + 1 < scrambled.size(); i += 2) {
    std::swap(scrambled[i], scrambled[i + 1]);
  }

  Server good_a = start("good-a", {reading}, true);
  Server good_b = start("good-b", {reading}, true);
  Server bad = start("scrambled", {scrambled}, true);
  Server broken = start("broken", {}, false);

  const auto bytes = std::make_shared<const std::string>("%PDF-fake");
  const std::string expected = "The survey team returned the equipment on time and in good condition.";

  // The majority order wins with the scrambled backend in front, and the
  // reconciliation for the losing streams rides on the page and onto the
  // wire, offsets in both directions.
  {
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {bad.target, good_a.target, good_b.target}, 144.0);
    require(source->page_count() == 1, "page count from the first backend");
    const auto page = source->extract_digital_page(1);
    require(page.has_value(), "consensus page extracted");
    require(joined_text(*page) == expected,
            "majority order wins over the scrambled leader");

    require(page->reconciliation.size() == 2,
            "each losing backend contributes a reconciliation");
    const grparse::SourceReconciliation* scrambled_rec = nullptr;
    const grparse::SourceReconciliation* agreeing_rec = nullptr;
    for (const auto& rec : page->reconciliation) {
      (rec.source == bad.target ? scrambled_rec : agreeing_rec) = &rec;
    }
    require(scrambled_rec != nullptr && agreeing_rec != nullptr,
            "reconciliations name their sources");
    require(scrambled_rec->matched == 12 && scrambled_rec->missing == 0,
            "all words of the scrambled stream link up");
    require(scrambled_rec->order_breaks > 0,
            "the scrambled stream's order breaks are annotated");
    require(agreeing_rec->order_breaks == 0 && agreeing_rec->matched == 12,
            "the agreeing stream links without breaks");
    require(!page->source_order_trusted,
            "a leg full of order breaks keeps the geometric re-order");
    const auto& first = scrambled_rec->links.front();
    require(first.consensus_index == 0 && first.consensus_utf_start == 0,
            "consensus side of the first link");
    // Pairwise swap put "The" second in the scrambled stream, after
    // "survey" and one joining space.
    require(first.source_index.has_value() && *first.source_index == 1 &&
                first.source_utf_start == 7,
            "source side of the first link points into the other stream");

    // The vote's winning half rides the page too: the winner's engine name
    // (the Probe backend name, not the dialed target), its score, and every
    // leg that voted.
    require(page->vote.has_value(), "the vote's winner is recorded");
    require(page->vote->winner.target == good_a.target &&
                page->vote->winner.engine == "good-a",
            "the first agreeing backend wins the tie and names its engine");
    require(page->vote->winner_score > 0.0, "the winning score is recorded");
    require(page->vote->legs.size() == 3, "every voting backend is a leg");

    grparse::AssemblyCursor cursor;
    ai::pipestream::parse::v1::PageData wire;
    grparse::append_page_data(*page, 1, &cursor, &wire);
    require(wire.reconciliation_size() == 2,
            "reconciliation crosses onto the wire");
    bool wire_checked = false;
    for (const auto& rec : wire.reconciliation()) {
      if (rec.source() != bad.target) continue;
      require(rec.matched() == 12 && rec.order_breaks() > 0 &&
                  rec.links_size() == 12,
              "wire counts and links match the page");
      require(rec.links(0).source_index() == 1 &&
                  rec.links(0).source_utf_start() == 7,
              "wire link keeps both offsets");
      wire_checked = true;
    }
    require(wire_checked, "the scrambled source is on the wire");

    // The assembled document claims the vote: one protomolt claim with the
    // winner's engine and score. The fake pages emit one cell per word, so
    // the page is one item per word; the pairwise swap breaks order at
    // every odd word, and exactly those items name the scrambled leg as
    // the source that deviated inside them.
    ai::pipestream::document::v1::Document document;
    std::string plain_text;
    grparse::AssemblyCursor document_cursor;
    grparse::append_page_to_document(*page, 1, &document_cursor, &document,
                                     &plain_text);
    grparse::append_consensus_claim({&*page}, &document);
    require(document.claims_size() == 1, "one claim for the vote");
    const auto& claim = document.claims(0).source();
    require(claim.collector() == "protomolt", "the vote claims as protomolt");
    require(claim.model() == "good-a", "the claim names the winning engine");
    require(claim.raw_score() == page->vote->winner_score &&
                claim.raw_score_kind() == "consensus_bigram_agreement" &&
                claim.raw_score_samples() == 1,
            "the claim carries the winning score, its kind, and its extent");
    require(document.texts_size() == 12, "one item per word cell");
    require(document.texts(0).text().base().field_sources().empty(),
            "an item whose word linked cleanly carries no vote attribution");
    const auto& field_sources =
        document.texts(1).text().base().field_sources();
    require(field_sources.size() == 2,
            "the deviating item names the vote and the deviating loser");
    require(field_sources[0].field() == "text" &&
                field_sources[0].source().collector() == "protomolt" &&
                field_sources[0].source().model() == "good-a",
            "the carried text is the vote winner's reading");
    require(field_sources[1].field() == "text" &&
                field_sources[1].source().collector() == "scrambled",
            "the deviating loser is named on the item");
    bool clean_leg_named = false;
    for (int item = 0; item < document.texts_size(); ++item) {
      for (const auto& entry : document.texts(item).text().base().field_sources()) {
        clean_leg_named = clean_leg_named || entry.source().collector() == "good-b";
      }
    }
    require(!clean_leg_named, "the agreeing leg did not deviate and is absent");
  }

  // A backend that cannot load the document drops out of the vote.
  {
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {broken.target, bad.target, good_a.target, good_b.target},
        144.0);
    const auto page = source->extract_digital_page(1);
    require(page.has_value() && joined_text(*page) == expected,
            "vote proceeds without the backend that failed to load");
    const cv::Mat mat = source->render_page(1);
    require(!mat.empty(), "raster comes from the first loaded backend");
  }

  // Two backends: agreement is symmetric, sentence continuity decides.
  {
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {bad.target, good_a.target}, 144.0);
    const auto page = source->extract_digital_page(1);
    require(page.has_value() && joined_text(*page) == expected,
            "continuity breaks the two-backend tie toward running text");
    require(!page->source_order_trusted,
            "the scrambled leg's break rate is far above the trust ceiling");
  }

  // A clean vote (every leg matched, no order breaks) trusts the winner's
  // emission order and says so on the page.
  {
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {good_a.target, good_b.target}, 144.0);
    const auto page = source->extract_digital_page(1);
    require(page.has_value() && joined_text(*page) == expected,
            "agreeing backends still vote");
    require(page->reconciliation.size() == 1 &&
                page->reconciliation.front().matched == 12 &&
                page->reconciliation.front().order_breaks == 0,
            "the clean leg reconciles completely");
    require(page->source_order_trusted,
            "a clean vote marks the page source-order-trusted");
  }

  // One healthy backend never votes, so nothing is trusted, nothing is
  // recorded, and the assembled document carries no claim at all.
  {
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {good_a.target}, 144.0);
    const auto page = source->extract_digital_page(1);
    require(page.has_value() && !page->source_order_trusted,
            "a single-candidate page is never trusted");
    require(!page->vote.has_value() && page->reconciliation.empty(),
            "a single-candidate page never voted");
    ai::pipestream::document::v1::Document document;
    std::string plain_text;
    grparse::AssemblyCursor cursor;
    grparse::append_page_to_document(*page, 1, &cursor, &document, &plain_text);
    grparse::append_consensus_claim({&*page}, &document);
    require(document.claims_size() == 0, "no vote, no claim");
    bool attributed = false;
    for (const auto& text : document.texts()) {
      attributed = attributed || !text.text().base().field_sources().empty();
    }
    require(!attributed, "no vote, no field sources");
  }

  // --- Multi-page failure paths ----------------------------------------
  // A four-page story, two agreeing replicas per scenario. The pages are
  // short on purpose: every word is one cell, so a page is one line per
  // word and the vote's fold is fully exercised by the assertions.
  const std::vector<std::vector<std::string>> story = {
      {"The", "survey", "team", "returned"},
      {"the", "equipment", "on", "time"},
      {"and", "in", "good", "condition"},
      {"before", "the", "afternoon", "deadline"},
  };
  const std::vector<std::string> story_text = {
      "The survey team returned",
      "the equipment on time",
      "and in good condition",
      "before the afternoon deadline",
  };

  // A backend that passes Probe but fails Parse on one page leaves that
  // page's vote to the healthy legs; the document still completes and the
  // leg is dialed for every page (one failure does not trip anything).
  {
    Server flaky = start("flaky", story, true);
    Server replica_a = start("replica-a", story, true);
    Server replica_b = start("replica-b", story, true);
    flaky.service->parse_fail_pages = {1};  // zero-based: document page 2

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {flaky.target, replica_a.target, replica_b.target}, 144.0);
    require(source->page_count() == 4, "multi-page count from the first backend");
    for (int page_number = 1; page_number <= 4; ++page_number) {
      const auto page = source->extract_digital_page(page_number);
      require(page.has_value() && joined_text(*page) == story_text[page_number - 1],
              "every page completes with the majority reading");
    }
    require(flaky.service->parse_calls == 4,
            "one failed page does not stop the leg being dialed");
    const auto page2 = source->extract_digital_page(2);
    require(page2->vote.has_value() && page2->vote->legs.size() == 2,
            "the failed leg casts no vote on the page it missed");
    require(page2->reconciliation.size() == 1,
            "only the healthy losing leg reconciles on that page");
  }

  // The circuit breaker: three consecutive per-page failures drop the leg
  // for the rest of the document, so page four costs two Parses, not
  // three, and its vote runs without the dead leg.
  {
    Server tripping = start("tripping", story, true);
    Server steady_a = start("steady-a", story, true);
    Server steady_b = start("steady-b", story, true);
    // Fails pages 1-3 (zero-based 0-2); page 4 would serve.
    tripping.service->parse_fail_pages = {0, 1, 2};

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {tripping.target, steady_a.target, steady_b.target}, 144.0);
    for (int page_number = 1; page_number <= 4; ++page_number) {
      const auto page = source->extract_digital_page(page_number);
      require(page.has_value() && joined_text(*page) == story_text[page_number - 1],
              "the vote carries every page while a leg fails");
    }
    require(tripping.service->parse_calls == 3,
            "the tripped leg is never dialed for page four");
    const auto page4 = source->extract_digital_page(4);
    require(page4->vote.has_value() && page4->vote->legs.size() == 2,
            "the disabled leg casts no vote once dropped");
  }

  // A page the leg serves resets the counter: failing pages 1, then
  // serving page 2, then failing 3-5 trips the breaker only after the
  // fifth page, so all five pages were dialed.
  {
    const std::vector<std::vector<std::string>> tale = {
        story[0], story[1], story[2], story[3], {"with", "the", "truck", "idling"},
    };
    Server resetting = start("resetting", tale, true);
    Server stable_a = start("stable-a", tale, true);
    Server stable_b = start("stable-b", tale, true);
    // Fails pages 1, 3, 4, 5 (zero-based 0, 2, 3, 4); page 2 serves.
    resetting.service->parse_fail_pages = {0, 2, 3, 4};

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {resetting.target, stable_a.target, stable_b.target}, 144.0);
    require(source->page_count() == 5, "five-page count from the first backend");
    for (int page_number = 1; page_number <= 4; ++page_number) {
      const auto page = source->extract_digital_page(page_number);
      require(page.has_value(),
              "the healthy legs carry every page while the counter resets");
    }
    const auto page5 = source->extract_digital_page(5);
    require(page5.has_value() && joined_text(*page5) == "with the truck idling",
            "page five still reads through the healthy legs");
    require(resetting.service->parse_calls == 5,
            "the served page reset the counter, so every page was dialed");
  }

  // A raster the leg serves resets the counter too: two failed Parses, a
  // served Render, then two more failed Parses leave the leg one failure
  // short of the breaker, so page five is still dialed.
  {
    const std::vector<std::vector<std::string>> tale = {
        story[0], story[1], story[2], story[3], {"with", "the", "truck", "idling"},
    };
    Server mixed = start("mixed", tale, true);
    Server sound_a = start("sound-a", tale, true);
    Server sound_b = start("sound-b", tale, true);
    mixed.service->parse_fail_pages = {0, 1, 2, 3};

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {mixed.target, sound_a.target, sound_b.target}, 144.0);
    require(source->extract_digital_page(1).has_value() &&
                source->extract_digital_page(2).has_value(),
            "the healthy legs carry the failed pages");
    require(!source->render_page(2).empty() && mixed.service->render_calls == 1,
            "the failing-text leg still serves the raster");
    for (int page_number = 3; page_number <= 5; ++page_number) {
      require(source->extract_digital_page(page_number).has_value(),
              "the healthy legs carry every page");
    }
    require(mixed.service->parse_calls == 5,
            "the served raster reset the counter, so every page was dialed");
  }

  // Legs that disagree on the page count: the document is the longest
  // reading, and a page past a shorter leg's end is no candidate from that
  // leg rather than a failure that would trip its breaker.
  {
    const std::vector<std::vector<std::string>> half = {story[0], story[1]};
    Server short_leg = start("short", half, true);
    Server long_a = start("long-a", story, true);
    Server long_b = start("long-b", story, true);

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {short_leg.target, long_a.target, long_b.target}, 144.0);
    require(source->page_count() == 4, "page count is the longest leg's");
    for (int page_number = 4; page_number >= 1; --page_number) {
      const auto page = source->extract_digital_page(page_number);
      require(page.has_value() && joined_text(*page) == story_text[page_number - 1],
              "every page reads, past the short leg's end too");
    }
    require(short_leg.service->parse_calls == 2,
            "the short leg is never dialed past its own end");
    const auto page2 = source->extract_digital_page(2);
    require(page2->vote.has_value() && page2->vote->legs.size() == 3,
            "pages past its end do not trip the short leg's breaker");
    require(!source->render_page(4).empty() && short_leg.service->render_calls == 0 &&
                long_a.service->render_calls == 1,
            "the raster past the short leg's end comes from the next leg");
  }

  // Render falls through: a backend whose Render fails never serves the
  // raster, and the next target does.
  {
    Server render_bad = start("render-bad", story, true);
    Server render_good = start("render-good", story, true);
    render_bad.service->fail_render = true;

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {render_bad.target, render_good.target}, 144.0);
    const cv::Mat mat = source->render_page(1);
    require(!mat.empty(), "the second backend serves the raster");
    require(render_bad.service->render_calls == 1 &&
                render_good.service->render_calls == 1,
            "render is tried once per target, in order");
  }

  // A malformed raster is a failed leg, not a failed page: the client
  // rejects it as InvalidDocument and the next target serves the raster.
  {
    Server short_leg = start("short-raster", story, true);
    Server render_good = start("render-good", story, true);
    short_leg.service->short_raster = true;

    const auto source = grparse::open_consensus_pdf_document(
        bytes, {short_leg.target, render_good.target}, 144.0);
    const cv::Mat mat = source->render_page(1);
    require(!mat.empty() && render_good.service->render_calls == 1,
            "the next backend serves the raster after a short one");
  }

  // Cancelling the consensus source cancels every leg: no later page call
  // reaches a backend.
  {
    Server leg_a = start("leg-a", story, true);
    Server leg_b = start("leg-b", story, true);
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {leg_a.target, leg_b.target}, 144.0);
    source->cancel();
    // A cancel is the request's: the page fails as cancelled, not as a
    // page without text or a bad document.
    require(failure_reason([&] { static_cast<void>(source->extract_digital_page(1)); }) ==
                grparse::PdfBackendFailure::kCancelled,
            "a cancelled source fails the text page as cancelled");
    require(failure_reason([&] { static_cast<void>(source->render_page(1)); }) ==
                grparse::PdfBackendFailure::kCancelled,
            "a cancelled source fails the raster as cancelled");
    require(leg_a.service->parse_calls == 0 && leg_b.service->parse_calls == 0 &&
                leg_a.service->render_calls == 0 && leg_b.service->render_calls == 0,
            "no backend is dialed after cancel");
  }

  // Every leg failing for a reason that is not the document's fault is an
  // outage, UNAVAILABLE, not INVALID_ARGUMENT: at the open (no leg
  // reachable), and on a page (every leg went away after the open).
  {
    require(failure_reason([&] {
              static_cast<void>(grparse::open_consensus_pdf_document(
                  bytes, {"127.0.0.1:1", "127.0.0.1:2"}, 144.0));
            }) == grparse::PdfBackendFailure::kUnavailable,
            "no reachable leg fails the open as an outage");
    Server gone_a = start("gone-a", story, true);
    Server gone_b = start("gone-b", story, true);
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {gone_a.target, gone_b.target}, 144.0);
    // The source holds a ParseStream session open on each leg: shutting
    // down now cancels them, as a backend going away would.
    gone_a.server->Shutdown(std::chrono::system_clock::now());
    gone_b.server->Shutdown(std::chrono::system_clock::now());
    require(failure_reason([&] { static_cast<void>(source->extract_digital_page(1)); }) ==
                grparse::PdfBackendFailure::kUnavailable,
            "every leg unreachable fails the text page as an outage");
    require(failure_reason([&] { static_cast<void>(source->render_page(1)); }) ==
                grparse::PdfBackendFailure::kUnavailable,
            "every leg unreachable fails the raster as an outage");

    // A leg that refuses the document keeps it the document's fault.
    Server refuses = start("refuses", {}, false);
    bool refused = false;
    try {
      static_cast<void>(grparse::open_consensus_pdf_document(
          bytes, {"127.0.0.1:1", refuses.target}, 144.0));
    } catch (const grparse::PdfBackendUnavailable&) {
    } catch (const grparse::InvalidDocument&) {
      refused = true;
    }
    require(refused, "a leg's load refusal keeps the failure INVALID_ARGUMENT");
  }

  // Opened on first use, a consensus source makes no backend call until
  // it is used, so a cancel before then fails the open as cancelled
  // without dialing any leg.
  {
    Server leg_a = start("lazy-a", story, true);
    Server leg_b = start("lazy-b", story, true);
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {leg_a.target, leg_b.target}, 144.0, grparse::SourceOpening::kOnFirstUse);
    source->cancel();
    require(failure_reason([&] { static_cast<void>(source->page_count()); }) ==
                grparse::PdfBackendFailure::kCancelled,
            "a cancel before first use fails the open as cancelled");
    require(leg_a.service->probe_calls == 0 && leg_b.service->probe_calls == 0,
            "no leg is dialed after cancel");
  }

  // The vote's word fold: ASCII case, curly quotes and dashes, soft
  // hyphens, Latin ligatures, and Latin-1 uppercase all land on the same
  // folded word the reconciliation keys on.
  {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"PDF", "pdf"},
        {"MixedCASE", "mixedcase"},
        {"don\xE2\x80\x99t", "don't"},              // right single quote
        {"\xE2\x80\x9Chello\xE2\x80\x9D", "\"hello\""},  // double curly quotes
        {"a\xE2\x80\x93" "b", "a-b"},                // en dash
        {"a\xE2\x80\x94" "b", "a-b"},                // em dash
        {"hy\xC2\xADphen", "hyphen"},               // soft hyphen
        {"\xEF\xAC\x81le", "file"},                 // fi ligature
        {"\xEF\xAC\x80\xEF\xAC\x84", "ffffl"},      // ff + ffl ligatures
        {"\xEF\xAC\x83ne", "ffine"},                // ffi ligature
        {"\xEF\xAC\x85op", "stop"},                 // long s t ligature
        {"CAF\xC3\x89", "caf\xC3\xA9"},             // Latin-1 uppercase E acute
    };
    for (const auto& [in, want] : cases) {
      require(grparse::fold_word(in) == want,
              "fold_word(\"" + in + "\") is \"" + want + "\"");
    }
  }

  // Legs may measure in different frames while the fleet moves to the
  // contract frame: one backend reports unshifted user space (no
  // page_space), another PAGE_SPACE_CROP_BOX. Each leg maps its own frame,
  // so on an offset CropBox and a turned page every leg places the page
  // where a single backend does, whichever leg wins the vote.
  for (const int rotation : {0, 90, 270}) {
    grparse_test::FakePdfPage page =
        grparse_test::text_page({"The survey team returned", "the equipment on time"}, rotation);
    page.crop_box = std::vector<double>{36, 48, 576, 756};
    const std::string pdf = "%PDF-frames-" + std::to_string(rotation);
    grparse_test::ScopedPdfBackend user_leg;
    grparse_test::ScopedPdfBackend crop_leg;
    crop_leg.backend().set_page_space(grparse_test::pdfv1::PAGE_SPACE_CROP_BOX);
    user_leg.backend().add_document(pdf, {page});
    crop_leg.backend().add_document(pdf, {page});
    const auto pdf_bytes = std::make_shared<const std::string>(pdf);
    const auto single = grparse::open_remote_pdf_document(pdf_bytes, user_leg.target(), 144.0)
                            ->extract_digital_page(1);
    require(single.has_value() && single->lines.size() == 2, "single-leg page read");
    for (const auto& order : std::vector<std::vector<std::string>>{
             {user_leg.target(), crop_leg.target()}, {crop_leg.target(), user_leg.target()}}) {
      const auto voted =
          grparse::open_consensus_pdf_document(pdf_bytes, order, 144.0)->extract_digital_page(1);
      const std::string what = "/Rotate " + std::to_string(rotation) +
                               (order.front() == crop_leg.target() ? ", contract-frame leg first"
                                                                   : ", user-space leg first");
      require(voted.has_value() && voted->lines.size() == single->lines.size(),
              what + ": consensus page read");
      require(voted->width == single->width && voted->height == single->height,
              what + ": same page size as one backend");
      for (size_t index = 0; index < voted->lines.size(); ++index) {
        require(voted->lines[index].polygon == single->lines[index].polygon,
                what + ": same line box as one backend");
      }
      for (const auto& rec : voted->reconciliation) {
        require(rec.missing == 0 && rec.order_breaks == 0, what + ": the legs agree");
      }
    }
  }

  // What one leg's backend says about its own read survives the vote: a leg
  // that skipped part of a page, or gave up on it, still took part in (or
  // dropped out of) deciding that page, and the caller hears it whichever
  // leg won and wherever the leg sits in the configured order.
  {
    const grparse_test::FakePdfPage clean =
        grparse_test::text_page({"The survey team returned", "the equipment on time"});
    grparse_test::FakePdfPage damaged = clean;
    damaged.warnings = {{"content stream damaged; 4 text objects skipped",
                         grparse_test::pdfv1::PDF_FAMILY_TEXT_CELLS}};
    grparse_test::FakePdfPage gave_up = clean;
    gave_up.warnings = {{"page skipped: bad xref entry"}};
    gave_up.no_chunk = true;
    const std::string pdf = "%PDF-leg-warnings";
    grparse_test::ScopedPdfBackend clean_leg;
    grparse_test::ScopedPdfBackend warned_leg;
    clean_leg.backend().add_document(pdf, {clean, clean});
    warned_leg.backend().add_document(pdf, {damaged, gave_up});
    const auto pdf_bytes = std::make_shared<const std::string>(pdf);
    namespace docv1 = ai::pipestream::document::v1;
    for (const auto& order : std::vector<std::vector<std::string>>{
             {clean_leg.target(), warned_leg.target()}, {warned_leg.target(), clean_leg.target()}}) {
      const std::string what =
          order.front() == warned_leg.target() ? "warned leg first" : "clean leg first";
      const auto source = grparse::open_consensus_pdf_document(pdf_bytes, order, 144.0);
      require(source->extract_digital_page(1).has_value(), what + ": page one is read");
      const auto first = source->page_warnings(1);
      require(first.size() == 1 && first[0].code == docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED &&
                  first[0].page_no == 1 && first[0].message.contains("4 text objects skipped"),
              what + ": the leg that skipped content says so through the vote");
      const auto second_page = source->extract_digital_page(2);
      require(second_page.has_value() && second_page->lines.size() == 2,
              what + ": page two is read by the leg that could");
      const auto second = source->page_warnings(2);
      require(second.size() == 1 &&
                  second[0].code == docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED &&
                  second[0].page_no == 2 && second[0].message.contains("bad xref entry"),
              what + ": the leg that gave up on the page says so through the vote");
    }
  }

  // Consensus Probe and Parse fan out concurrently across all legs instead of
  // serializing their RPC latencies.
  {
    struct Barrier {
      std::mutex mutex;
      std::condition_variable ready;
      int in_flight = 0;
      int peak = 0;
      bool opened = false;

      void enter(int target) {
        std::unique_lock<std::mutex> lock(mutex);
        ++in_flight;
        peak = std::max(peak, in_flight);
        if (in_flight >= target) {
          opened = true;
          ready.notify_all();
        }
        ready.wait_for(lock, std::chrono::seconds(5),
                       [this] { return opened; });
        --in_flight;
      }
    };

    Barrier probe_barrier;
    Barrier parse_barrier;
    Server par_a = start("par-a", {reading}, true);
    Server par_b = start("par-b", {reading}, true);
    Server par_c = start("par-c", {reading}, true);
    for (Server* leg : {&par_a, &par_b, &par_c}) {
      leg->service->on_probe = [&probe_barrier] { probe_barrier.enter(3); };
      leg->service->on_parse = [&parse_barrier] { parse_barrier.enter(3); };
    }
    const auto source = grparse::open_consensus_pdf_document(
        bytes, {par_a.target, par_b.target, par_c.target}, 144.0);
    require(probe_barrier.opened && probe_barrier.peak == 3,
            "all three legs probe concurrently during open");
    const auto page = source->extract_digital_page(1);
    require(page.has_value() && joined_text(*page) == expected,
            "concurrent consensus page extracted");
    require(parse_barrier.opened && parse_barrier.peak == 3,
            "all three legs parse concurrently during extract_digital_page");
  }

  const auto targets =
      grparse::split_backend_targets(" a:1 , b:2,c:3 ,, ");
  require(targets == std::vector<std::string>({"a:1", "b:2", "c:3"}),
          "target splitting trims and skips empties");

  std::println("consensus-page-source-test: all checks passed");
  return 0;
}
