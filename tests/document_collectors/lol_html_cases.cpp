// The lol-html collector: the rules it is sent, the page's identity and its
// JSON-LD, and its failures.

#include "cases.h"
#include "lol_html_rules.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "lolhtml/v1/lolhtml_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace document_collectors_test {

namespace {

// The lol-html wire carries no document event, so unlike every other fake
// this one serves raw match events and the assertions land on the client's
// own fold.
class FakeLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  enum class Mode { kOk, kError, kPageIdentity };
  explicit FakeLolHtmlService(Mode mode) : mode_(mode) {}

  grpc::Status Extract(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>*
          stream) override {
    lolv1::ExtractRequest request;
    lolv1::ExtractOptions options;
    bool options_seen = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
        options_seen = true;
      } else {
        bytes += request.chunk();
      }
    }
    if (!options_seen || options.rules_size() != 2 ||
        options.rules(0).id() != "links" ||
        options.rules(0).selector() != "a[href]" ||
        options.rules(0).captures_size() != 3 || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake lol-html expects the typed rules and bytes");
    }
    lolv1::ExtractResponse event;
    event.mutable_started()->set_rule_count(2);
    stream->Write(event);
    event.Clear();
    if (mode_ == Mode::kError) {
      auto* error = event.mutable_error();
      error->set_code(lolv1::PARSE_ERROR_CODE_PARSING_AMBIGUITY);
      error->set_message("refused to guess");
      stream->Write(event);
      return grpc::Status::OK;
    }
    if (mode_ == Mode::kPageIdentity) {
      // The page's own identity, exactly as the wire types it: the html
      // language, the canonical link, two meta pairs in their two spellings,
      // the title element and its text, and an anchor whose href sits behind
      // a non-ASCII attribute value.
      write_element(stream, "page", "html", {{"lang", "en-GB"}});
      write_element(stream, "page", "link",
                    {{"rel", "alternate canonical"},
                     {"href", "https://example.com/canonical"}});
      write_element(stream, "page", "meta",
                    {{"name", "description"}, {"content", "A na\xC3\xAFve page"}});
      write_element(stream, "page", "meta",
                    {{"property", "og:title"}, {"content", "Na\xC3\xAFve"}});
      write_element(stream, "page", "title", {});
      write_text(stream, "page", "Na\xC3\xAFve Example", lolv1::TEXT_TYPE_RCDATA);
      write_element(stream, "links", "a",
                    {{"title", "na\xC3\xAFve \xE2\x98\x83"}, {"href", "/na\xC3\xAFve"}});
      write_text(stream, "links", "About us", lolv1::TEXT_TYPE_DATA);
      auto* done = event.mutable_finished();
      done->set_bytes_parsed(bytes.size());
      (*done->mutable_matches_by_rule())["links"] = 1;
      (*done->mutable_matches_by_rule())["page"] = 5;
      stream->Write(event);
      return grpc::Status::OK;
    }
    auto* element = event.mutable_element();
    element->set_rule_id("links");
    element->set_tag_name("a");
    auto* attribute = element->add_attributes();
    attribute->set_name("href");
    attribute->set_value("/about");
    stream->Write(event);
    event.Clear();
    auto* text = event.mutable_text();
    text->set_rule_id("links");
    text->set_text("About us");
    text->set_text_type(lolv1::TEXT_TYPE_DATA);
    stream->Write(event);
    event.Clear();
    auto* finished = event.mutable_finished();
    finished->set_bytes_parsed(bytes.size());
    (*finished->mutable_matches_by_rule())["links"] = 1;
    (*finished->mutable_matches_by_rule())["headings"] = 0;
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  using Writer = grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>;

  static void write_element(
      Writer* stream, const std::string& rule, const std::string& tag,
      const std::vector<std::pair<std::string, std::string>>& attributes) {
    lolv1::ExtractResponse event;
    auto* element = event.mutable_element();
    element->set_rule_id(rule);
    element->set_tag_name(tag);
    for (const auto& [name, value] : attributes) {
      auto* attribute = element->add_attributes();
      attribute->set_name(name);
      attribute->set_name_raw(name);
      attribute->set_value(value);
    }
    stream->Write(event);
  }

  static void write_text(Writer* stream, const std::string& rule,
                         const std::string& text, lolv1::TextType type) {
    lolv1::ExtractResponse event;
    auto* node = event.mutable_text();
    node->set_rule_id(rule);
    node->set_text(text);
    node->set_text_type(type);
    node->set_last_in_node(true);
    stream->Write(event);
  }

  Mode mode_;
};

}  // namespace

void verify_lol_html_forwards_rules_and_folds() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kOk);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(),
      "<a href=\"/about\">About us</a>");
  require(outcome.success, "lol-html collection succeeds: " + outcome.error);
  require(outcome.document.groups_size() == 1 &&
              outcome.document.groups(0).name() == "links" &&
              outcome.document.groups(0).parent().ref() == "#/body",
          "matches fold into one group per rule, parented to the body");
  require(outcome.document.texts_size() == 2 &&
              outcome.document.texts(0).text().base().text() ==
                  "<a href=\"/about\">" &&
              outcome.document.texts(1).text().base().text() == "About us",
          "the element match and its text fold in arrival order");
  require(outcome.document.texts(0).text().base().parent().ref() == "#/groups/0" &&
              outcome.document.groups(0).children_size() == 2,
          "folded items parent onto their rule's group reciprocally");
  require(outcome.document.texts(0).text().base().source(0).collector().collector() ==
              "lol-html",
          "folded items carry the lol-html collector source");
  const auto& anchor = outcome.document.texts(0).text().base();
  require(anchor.spans_size() == 1 && anchor.spans(0).hyperlink() == "/about" &&
              anchor.spans(0).range().start() == 9 &&
              anchor.spans(0).range().end() == 15,
          "the typed href becomes a hyperlink run over its own characters");
  require(anchor.hyperlink() == "/about",
          "the first link also fills the item's primary hyperlink slot");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] == "rule 'headings' matched nothing",
          "a zero-match rule surfaces as a warning");
}

void verify_lol_html_captures_page_identity() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kPageIdentity);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(), "<html lang=\"en-GB\">");
  require(outcome.success, "lol-html collection succeeds: " + outcome.error);
  require(outcome.document.origin().web().canonical_uri() ==
              "https://example.com/canonical",
          "a rel=canonical link reaches the web provenance, tokens beside it "
          "notwithstanding");
  require(outcome.document.source_meta().language() == "en-GB",
          "the html lang attribute becomes the document's declared language");
  require(outcome.document.source_meta().title() == "Na\xC3\xAFve Example" &&
              outcome.document.name() == "Na\xC3\xAFve Example",
          "the title element's text names the document");
  require(outcome.document.meta_tags_size() == 3 &&
              outcome.document.meta_tags(0).name() == "description" &&
              outcome.document.meta_tags(0).content() == "A na\xC3\xAFve page" &&
              outcome.document.meta_tags(1).name() == "og:title" &&
              outcome.document.meta_tags(2).name() == "title" &&
              outcome.document.meta_tags(2).content() == "Na\xC3\xAFve Example",
          "meta pairs land under whichever key spelling the page wrote, and "
          "the title lands beside them");

  // The anchor's pseudo-tag: `<a title="naïve ☃" href="/naïve">`. The href
  // value spans code points 25 to 31; a byte count would say 28 to 35.
  const auto& anchor = outcome.document.texts(6).text().base();
  require(anchor.text() ==
              "<a title=\"na\xC3\xAFve \xE2\x98\x83\" href=\"/na\xC3\xAFve\">",
          "the anchor folds as its verbatim pseudo-tag");
  require(anchor.spans_size() == 1 && anchor.spans(0).hyperlink() == "/na\xC3\xAFve" &&
              anchor.spans(0).link_title() == "na\xC3\xAFve \xE2\x98\x83" &&
              anchor.spans(0).range().start() == 25 &&
              anchor.spans(0).range().end() == 31,
          "hyperlink runs are code-point ranges, unshifted by a multi-byte "
          "attribute value before them, and carry the link title");
}

namespace {

// Three JSON-LD scripts: one that says something of every value shape, one
// that is not JSON, and one that defines its terms in an inline context.
constexpr std::string_view kArticleJsonLd = R"json({
  "@context": "https://schema.org",
  "@id": "https://example.org/a",
  "@type": "Article",
  "headline": "Parsing at scale",
  "author": {"@type": "Person", "name": "Ada"},
  "wordCount": 1200,
  "ratingValue": 4.5,
  "isAccessibleForFree": true,
  "about": ["search", {"@id": "https://example.org/topics/rag"}],
  "name": {"@value": "Analyse", "@language": "de"},
  "datePublished": {"@value": "2026-11-24", "@type": "Date"},
  "comment": null
})json";

constexpr std::string_view kBrokenJsonLd = R"json({"@type": "Article",})json";

constexpr std::string_view kInlineContextJsonLd =
    R"json({"@context": {"title": "http://purl.org/dc/terms/title"}, "@type": "Thing", "title": "T"})json";

class JsonLdLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  grpc::Status Extract(grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>* stream) override {
    lolv1::ExtractRequest request;
    while (stream->Read(&request)) {}
    uint64_t ordinal = 0;
    for (const std::string_view block : {kArticleJsonLd, kBrokenJsonLd, kInlineContextJsonLd}) {
      ++ordinal;
      lolv1::ExtractResponse event;
      auto* el = event.mutable_element();
      el->set_rule_id("links");
      el->set_match_ordinal(ordinal);
      el->set_tag_name("script");
      el->set_tag_name_raw("script");
      el->set_namespace_(lolv1::NAMESPACE_HTML);
      el->set_can_have_content(true);
      auto* type = el->add_attributes();
      type->set_name("type");
      type->set_name_raw("type");
      type->set_value("application/ld+json");
      type->set_value_present(true);
      stream->Write(event);
      event.Clear();
      auto* node = event.mutable_text();
      node->set_rule_id("links");
      node->set_match_ordinal(ordinal);
      node->set_text(std::string(block));
      node->set_last_in_node(true);
      node->set_text_type(lolv1::TEXT_TYPE_SCRIPT_DATA);
      stream->Write(event);
      event.Clear();
      event.mutable_end_tag()->set_rule_id("links");
      event.mutable_end_tag()->set_match_ordinal(ordinal);
      event.mutable_end_tag()->set_name("script");
      stream->Write(event);
    }
    lolv1::ExtractResponse event;
    event.mutable_finished()->set_bytes_parsed(900);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

// A JSON-LD script is machine-readable data, so it reaches the document as
// typed items a consumer reads without parsing JSON, and a block that
// cannot be decoded says so with a typed warning on the item that holds
// its text.
void verify_lol_html_decodes_json_ld() {
  JsonLdLolHtmlService service;
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_lol_html_document(server.channel(), lol_html_options(), "<script/>");
  require(outcome.success, "lol-html collection with JSON-LD succeeds: " + outcome.error);
  const auto ref_of = [&](std::string_view text) {
    for (const auto& item : outcome.document.texts()) {
      if (item.text().base().text() == text) return item.text().base().self_ref();
    }
    return std::string("(no item holds the script text)");
  };
  require(outcome.document.structured_data_size() == 3,
          "each JSON-LD script is one structured data entry, got " +
              std::to_string(outcome.document.structured_data_size()));

  docv1::StructuredData article;
  article.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  article.add_contexts("https://schema.org");
  article.set_item_ref(ref_of(kArticleJsonLd));
  auto* item = article.add_items();
  item->set_id("https://example.org/a");
  item->add_types("Article");
  const auto property = [&](const char* name) {
    auto* added = item->add_properties();
    added->set_name(name);
    return added;
  };
  property("headline")->add_values()->set_text("Parsing at scale");
  auto* author = property("author")->add_values()->mutable_item();
  author->add_types("Person");
  auto* author_name = author->add_properties();
  author_name->set_name("name");
  author_name->add_values()->set_text("Ada");
  property("wordCount")->add_values()->set_integer(1200);
  property("ratingValue")->add_values()->set_number(4.5);
  property("isAccessibleForFree")->add_values()->set_boolean(true);
  auto* about = property("about");
  about->add_values()->set_text("search");
  about->add_values()->set_reference("https://example.org/topics/rag");
  auto* name = property("name")->add_values();
  name->set_text("Analyse");
  name->set_language("de");
  auto* published = property("datePublished")->add_values();
  published->set_text("2026-11-24");
  published->set_datatype("Date");
  property("comment");  // Stated with no value: the name stays, no value does.
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(0), article),
          "every value shape of the block is a typed value: " +
              outcome.document.structured_data(0).ShortDebugString());

  docv1::StructuredData broken;
  broken.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  broken.set_item_ref(ref_of(kBrokenJsonLd));
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(1), broken),
          "a block that is not JSON keeps its entry and has no items: " +
              outcome.document.structured_data(1).ShortDebugString());

  docv1::StructuredData inline_context;
  inline_context.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  inline_context.set_item_ref(ref_of(kInlineContextJsonLd));
  auto* thing = inline_context.add_items();
  thing->add_types("Thing");
  auto* title = thing->add_properties();
  title->set_name("title");
  title->add_values()->set_text("T");
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(2), inline_context),
          "a block with an inline context keeps its items under the names it wrote: " +
              outcome.document.structured_data(2).ShortDebugString());

  std::string seen;
  for (const grparse::Warning& warning : outcome.warnings) seen += "[" + warning.message + "]";
  require(outcome.warnings.size() == 2, "the two blocks that lost something each warn: " + seen);
  require(outcome.warnings[0].code == docv1::WARNING_CODE_STRUCTURED_DATA_NOT_DECODED &&
              outcome.warnings[0].item_ref == ref_of(kBrokenJsonLd),
          "the block that is not JSON is named by a typed warning on its item: " + seen);
  require(outcome.warnings[1].code == docv1::WARNING_CODE_SOURCE_CONSTRUCT_UNMAPPED &&
              outcome.warnings[1].item_ref == ref_of(kInlineContextJsonLd) &&
              outcome.warnings[1].count == uint64_t{1},
          "the inline context that is not decoded is named too: " + seen);
}

void verify_lol_html_without_rules_never_dials() {
  const auto outcome =
      grparse::collect_lol_html_document(nullptr, std::nullopt, "<p>hi</p>");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              outcome.error.contains("lol_html_options"),
          "missing lol_html_options degrades before dialing");
}

void verify_lol_html_in_band_error_is_terminal() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kError);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(), "<select><xmp><script>");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              outcome.error.contains("PARSE_ERROR_CODE_PARSING_AMBIGUITY"),
          "the in-band terminal error fails the outcome with its typed code");
}

}  // namespace document_collectors_test

