#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/warning.h"
#include "lolhtml/v1/lolhtml_service.pb.h"

namespace grparse::lol_html {

namespace docv1 = ai::pipestream::document::v1;
namespace lolv1 = lolhtml::v1;

void add_byte_provenance(docv1::TextItemBase* base, const lolv1::SourceSpan& span,
                         uint64_t cp_start, uint64_t cp_end);

// The one collector wire with no document event: the match stream IS the
// product, so the fold happens here. Identified matches each own a group
// and one visible text item; nested matches retain their parent group. Tag
// transcripts stay in furniture. Ordinal zero retains the legacy transcript
// path for servers predating match identity and for document-scope events.
class LolHtmlFold {
 public:
  LolHtmlFold(docv1::Document& document, const lolv1::ExtractOptions& options,
              std::vector<Warning>& warnings);

  void started(const lolv1::ExtractStarted& started);
  void element(const lolv1::ElementMatched& matched);
  void text_node(const lolv1::TextNode& node);
  void comment(const lolv1::CommentFound& found);
  void doctype(const lolv1::DoctypeFound& found);
  void end_tag(const lolv1::EndTagFound& found);
  void finish();

 private:
  using InstanceKey = std::pair<std::string, uint64_t>;
  static constexpr size_t kBufferedTextBytes = 16U * 1024U * 1024U;
  struct Instance {
    int group = -1;
    int item = -1;
    std::string tag;
    std::string fallback;
    std::string href;
    std::string title;
    std::string lang;
    bool json_ld = false;
    bool closed = false;
    std::string raw;
    lolv1::TextType type = lolv1::TEXT_TYPE_UNSPECIFIED;
    std::optional<lolv1::SourceSpan> span;
  };

  // One hyperlink run: the code-point range it occupies in the item's text,
  // and the href itself.
  using Link = std::pair<std::pair<uint64_t, uint64_t>, std::string>;

  struct AttrProv {
    lolv1::SourceSpan span;
    uint64_t cp_start = 0;
    uint64_t cp_end = 0;
  };

  struct ActiveElement {
    std::string lower_tag;
    std::string display_tag;
    lolv1::Namespace ns = lolv1::NAMESPACE_UNSPECIFIED;
    bool is_json_ld = false;
  };

  struct RawTextBuffer {
    bool active = false;
    std::string raw;
    lolv1::TextType text_type = lolv1::TEXT_TYPE_UNSPECIFIED;
    bool has_span = false;
    lolv1::SourceSpan span;
  };

  // Text by rule, and what both paths add to the document (lol_html_fold.cpp).
  void flush_raw_text(const std::string& rule_id);
  void emit_text_node(const std::string& rule_id, std::string text, std::string orig,
                      lolv1::TextType text_type, const std::optional<lolv1::SourceSpan>& span);
  int group_ref(const std::string& rule);
  docv1::TextItemBase* add_text(const std::string& rule, std::string text,
                                std::optional<std::string> orig = std::nullopt);
  void append_bounded(std::string_view text, std::string* output);
  void note_text_limit();
  docv1::TextItemBase* add_furniture(std::string text);

  // Identified matches (lol_html_instances.cpp).
  void instance_element(const lolv1::ElementMatched& matched);
  void instance_text(const lolv1::TextNode& node);
  void append_instance_node(Instance& instance, std::string_view text, std::string_view orig,
                            const std::optional<lolv1::SourceSpan>& span);
  void flush_instance_text(Instance& instance);
  void close_instance(Instance& instance);
  docv1::TextItemBase* item_base(const Instance& instance);

  // What one element event says of itself (lol_html_element.cpp).
  static void attributes(const lolv1::ElementMatched& matched, docv1::TextItemBase* base);
  static void stamp_element_origin(docv1::TextItemBase* base, const std::string& element_name,
                                   lolv1::Namespace ns);
  static std::string pseudo_tag(const std::string& display_tag,
                                const lolv1::ElementMatched& matched, std::string* orig_out,
                                std::vector<Link>* links, std::vector<AttrProv>* attr_provs,
                                uint64_t* total_points);
  static std::optional<std::string> attribute_value(const lolv1::ElementMatched& matched,
                                                    std::string_view name);

  // What an element says of the page (lol_html_page.cpp).
  void capture_page_identity(const std::string& tag, const lolv1::ElementMatched& matched);
  void promote_meta_to_source_meta(std::string_view key, const std::string& lower_name,
                                   const std::string& content);
  void add_json_ld(std::string_view text, const std::string& item_ref);

  std::map<InstanceKey, Instance> instances_;
  std::map<std::string, std::vector<uint64_t>> open_by_rule_;
  size_t buffered_text_bytes_ = 0;
  bool text_limit_warned_ = false;
  docv1::Document& document_;
  bool raw_text_chunks_ = false;
  std::vector<Warning>& warnings_;
  std::map<std::string, int> groups_by_rule_;
  std::map<std::string, ActiveElement> element_by_rule_;
  std::map<std::string, RawTextBuffer> raw_text_by_rule_;
  std::map<std::string, bool> json_ld_rules_;
};

}  // namespace grparse::lol_html
