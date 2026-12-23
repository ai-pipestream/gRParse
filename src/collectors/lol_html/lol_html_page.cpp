#include "lol_html_fold.h"

#include <string>
#include <string_view>

#include "grparse/structured_data.h"
#include "html_text.h"

namespace grparse::lol_html {

namespace docv1 = ai::pipestream::document::v1;
namespace lolv1 = lolhtml::v1;

// Page-level identity the fold recognizes on sight. The wire types every
// attribute, so these land in their typed slots instead of being smeared
// into the pseudo-tag string with everything else; the string still
// carries them, because it is the verbatim transcript.
void LolHtmlFold::capture_page_identity(const std::string& tag,
                                        const lolv1::ElementMatched& matched) {
  if (tag == "link") {
    const auto rel = attribute_value(matched, "rel");
    const auto href = attribute_value(matched, "href");
    // rel is a space-separated token list; canonical may sit beside others.
    if (rel && href && !href->empty() && lowercase_ascii(*rel).contains("canonical") &&
        !document_.origin().web().has_canonical_uri()) {
      document_.mutable_origin()->mutable_web()->set_canonical_uri(*href);
    }
    return;
  }
  if (tag == "html") {
    if (const auto lang = attribute_value(matched, "lang")) {
      if (!lang->empty() && !document_.source_meta().has_language()) {
        document_.mutable_source_meta()->set_language(*lang);
      }
    }
    return;
  }
  if (tag != "meta") return;
  // A <meta> is a name/content pair whichever of the three key spellings
  // it uses; MetaTag.name keeps the spelling the page wrote. A standalone
  // <meta charset="..."> is also recorded as a meta pair.
  const auto content = attribute_value(matched, "content");
  if (!content) {
    if (const auto charset = attribute_value(matched, "charset");
        charset && !charset->empty()) {
      docv1::MetaTag* tag_pair = document_.add_meta_tags();
      tag_pair->set_name("charset");
      tag_pair->set_content(*charset);
    }
    return;
  }
  for (const std::string_view key : {"name", "property", "http-equiv"}) {
    const auto name = attribute_value(matched, key);
    if (!name || name->empty()) continue;
    docv1::MetaTag* tag_pair = document_.add_meta_tags();
    tag_pair->set_name(*name);
    tag_pair->set_content(*content);
    promote_meta_to_source_meta(key, lowercase_ascii(*name), *content);
    return;
  }
}

void LolHtmlFold::promote_meta_to_source_meta(std::string_view key, const std::string& lower_name,
                                              const std::string& content) {
  const std::string_view trimmed = trim_ascii(content);
  if (trimmed.empty()) return;
  if (lower_name == "author" || lower_name == "dc.creator" ||
      lower_name == "dcterms.creator" || lower_name == "article:author") {
    document_.mutable_source_meta()->add_authors(std::string(trimmed));
    return;
  }
  if (lower_name == "generator") {
    if (!document_.source_meta().has_generator()) {
      document_.mutable_source_meta()->set_generator(std::string(trimmed));
    }
    return;
  }
  if (lower_name == "keywords") {
    std::string_view rest = trimmed;
    while (!rest.empty()) {
      const size_t comma = rest.find(',');
      const std::string_view token =
          trim_ascii(comma == std::string_view::npos ? rest : rest.substr(0, comma));
      if (!token.empty()) {
        document_.mutable_source_meta()->add_keywords(std::string(token));
      }
      if (comma == std::string_view::npos) break;
      rest.remove_prefix(comma + 1);
    }
    return;
  }
  if (lower_name == "subject" || lower_name == "dc.subject" ||
      lower_name == "dcterms.subject") {
    if (!document_.source_meta().has_subject()) {
      document_.mutable_source_meta()->set_subject(std::string(trimmed));
    }
    return;
  }
  if (lower_name == "content-language" || lower_name == "language" ||
      lower_name == "dc.language" || lower_name == "dcterms.language") {
    if (!document_.source_meta().has_language()) {
      document_.mutable_source_meta()->set_language(std::string(trimmed));
    }
    if (key == "http-equiv" && !document_.origin().web().has_content_language()) {
      document_.mutable_origin()->mutable_web()->set_content_language(std::string(trimmed));
    }
  }
}

// One JSON-LD script, decoded into the things it describes. The script's
// own text is not copied: it is the text of the item at `item_ref`, and
// the entry points there. A block that does not parse keeps its entry
// (the document still says the page holds one) with no items, and a
// typed warning says so.
void LolHtmlFold::add_json_ld(std::string_view text, const std::string& item_ref) {
  docv1::StructuredData* data = document_.add_structured_data();
  data->set_item_ref(item_ref);
  const JsonLdDecode decode = decode_json_ld(text, data);
  if (!decode.decoded) {
    warnings_.push_back(Warning(docv1::WARNING_CODE_STRUCTURED_DATA_NOT_DECODED,
                                "lol-html: a JSON-LD block was not decoded: " + decode.error +
                                    "; its text is in the document, its items are not")
                            .on_item(item_ref));
    return;
  }
  if (decode.inline_contexts > 0) {
    warnings_.push_back(Warning(docv1::WARNING_CODE_SOURCE_CONSTRUCT_UNMAPPED,
                                "lol-html: a JSON-LD block defines its terms in an inline "
                                "@context, which is not decoded; the items keep the names "
                                "the block wrote")
                            .on_item(item_ref)
                            .times(decode.inline_contexts));
  }
}

}  // namespace grparse::lol_html
