#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"

namespace grparse {

// Rebuilds a Document from the streaming surface's page events, the way a
// client does (the fold DocumentRepairDelta's proto comment describes): each
// item at the arena index its self_ref names, page metadata into the page
// map, and the top-level body and furniture children recovered from the
// pages' body orders and parent refs. The server folds the pages it streams
// so it can tell clients what the whole-document passes changed.
//
// A page preview's bytes (page_meta.image.data) are not kept: the page event
// already took them to the client, and no whole-document pass reads them, so
// the fold holds their SHA-256 instead (preview_digests) and a stream keeps no
// second copy of every preview. repair_delta takes the digests to tell an
// unchanged preview from a changed one.
class PageFold {
 public:
  void fold(const ai::pipestream::parse::v1::PageData& page);
  bool empty() const { return pages_ == 0; }
  const ai::pipestream::document::v1::Document& document() const { return document_; }
  // SHA-256 of each folded page's preview bytes, by page number; a page whose
  // event carried no preview bytes has no entry.
  const std::map<int32_t, std::string>& preview_digests() const { return preview_digests_; }

 private:
  ai::pipestream::document::v1::Document document_;
  std::map<int32_t, std::string> preview_digests_;
  std::unordered_set<std::string> body_;
  std::unordered_set<std::string> furniture_;
  int pages_ = 0;
};

// Sets each section header `levels` names (by self_ref) to its level: what
// a client does with the complete event's section_header_levels.
void apply_section_header_levels(const std::map<std::string, int32_t>& levels,
                                 ai::pipestream::document::v1::Document* document);

// What turns `before` (a fold of page events) into `after` (the same
// document once the whole-document passes ran), given the ref renumbering
// those passes applied (ReferenceRenameLog). Empty when `after` already is
// the fold, renamed. `folded_previews` is the PageFold's preview_digests when
// `before` is (a copy of) a PageFold's document: a page of `after` whose
// preview bytes hash to the folded digest is unchanged, and one without bytes
// is compared with the folded page, which has none either.
std::optional<ai::pipestream::parse::v1::DocumentRepairDelta> repair_delta(
    const ai::pipestream::document::v1::Document& before,
    const ai::pipestream::document::v1::Document& after,
    const std::map<std::string, std::string>& renamed,
    ai::pipestream::parse::v1::Collector collector,
    const std::map<int32_t, std::string>* folded_previews = nullptr);

// Applies a delta to a fold, the client's side of repair_delta. False when
// the delta names an arena slot neither it nor the fold fills.
bool apply_repair_delta(const ai::pipestream::parse::v1::DocumentRepairDelta& delta,
                        ai::pipestream::document::v1::Document* document);

}  // namespace grparse
