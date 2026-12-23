#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/document_collectors.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/page_scheduler.h"
#include "../source_parse.h"

namespace grparse {

// The CV path is the only collector that knows where its text lands in the
// document's text stream. Its offset rows are kept here and only published
// when that collector turns out to be the whole document.
using CvOffsets =
    std::shared_ptr<google::protobuf::RepeatedPtrField<ai::pipestream::parse::v1::TextOffset>>;
// Likewise the only collector that measured its pages: its read quality is
// kept here and published on the response whenever it read any page.
using CvConfidence = std::shared_ptr<std::optional<ai::pipestream::parse::v1::ConfidenceScores>>;

// The in-process CV collector: the page scheduler's layout, OCR, and model
// pipeline over rendered pages, assembled into a document fragment. Never
// throws; failures become the outcome. The tuning rides as a call parameter
// because the pdf routing leg re-enters this path with the inspector's OCR
// page set applied.
class CvCollector {
 public:
  CvCollector(const ParseCall& call, PageScheduler& scheduler,
              std::shared_ptr<const std::string> bytes, bool pdf, CvOffsets offsets,
              CvConfidence confidence, HeadingOptions heading_options,
              CollectorDeadline deadline)
      : call_(call),
        scheduler_(scheduler),
        bytes_(std::move(bytes)),
        pdf_(pdf),
        offsets_(std::move(offsets)),
        confidence_(std::move(confidence)),
        heading_options_(std::move(heading_options)),
        deadline_(deadline),
        sha256_(std::make_shared<RequestDigest>()) {}

  CollectorOutcome operator()(const PageScheduler::OcrTuning& tuning) const;

  // The request's SHA-256 if a CV run already computed it, else empty, so
  // a later backend call on the same bytes can reuse it.
  std::string computed_sha256() const;

 private:
  // The request's SHA-256, shared by every copy of this collector; empty
  // until a CV run needed it.
  struct RequestDigest {
    std::mutex mutex;
    std::string hex;
  };

  // Every page one submission produced, in page order.
  struct PageSet {
    std::map<int, std::shared_ptr<const OcrPage>> pages;
    int total_pages = 0;
  };

  std::optional<CollectorOutcome> collect_pages(const PageScheduler::OcrTuning& tuning,
                                                PageSet* collected) const;
  CollectorOutcome assemble(const PageSet& collected, const PageScheduler::OcrTuning& tuning) const;

  ParseCall call_;
  PageScheduler& scheduler_;
  std::shared_ptr<const std::string> bytes_;
  bool pdf_;
  CvOffsets offsets_;
  CvConfidence confidence_;
  HeadingOptions heading_options_;
  CollectorDeadline deadline_;
  std::shared_ptr<RequestDigest> sha256_;
};

}  // namespace grparse
