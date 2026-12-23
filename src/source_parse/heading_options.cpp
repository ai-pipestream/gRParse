// The heading hierarchy options: their checks, the numbering schemes they
// name, and the HeadingOptions they resolve to.

#include "../source_parse.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/heading_hierarchy.h"
#include "../heading_numbering_lexicon.h"
#include "option_checks.h"

namespace pipestream = ai::pipestream;

namespace grparse {

grpc::Status validate_heading_options(
    const pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface) {
  if (!options.has_pdf_heading_hierarchy_options()) return grpc::Status::OK;
  const auto& heading = options.pdf_heading_hierarchy_options();
  using pipestream::parse::v1::OPTION_REJECTION_REASON_CONFLICT;
  using pipestream::parse::v1::OPTION_REJECTION_REASON_OUT_OF_RANGE;
  if (options.has_do_pdf_heading_hierarchy() && heading.has_enabled() &&
      options.do_pdf_heading_hierarchy() != heading.enabled()) {
    return option_rejected("pdf_heading_hierarchy_options.enabled",
                           OPTION_REJECTION_REASON_CONFLICT,
                           heading.enabled() ? "true" : "false",
                           surface + ": do_pdf_heading_hierarchy and "
                                     "pdf_heading_hierarchy_options.enabled disagree");
  }
  if (heading.has_max_level() && (heading.max_level() < 1 || heading.max_level() > 6)) {
    return option_rejected("pdf_heading_hierarchy_options.max_level",
                           OPTION_REJECTION_REASON_OUT_OF_RANGE,
                           std::to_string(heading.max_level()),
                           surface + ": pdf_heading_hierarchy_options.max_level must be in [1, 6]");
  }
  if (heading.has_style_size_tolerance() &&
      !(heading.style_size_tolerance() >= 0.0 && heading.style_size_tolerance() < 1.0)) {
    return option_rejected("pdf_heading_hierarchy_options.style_size_tolerance",
                           OPTION_REJECTION_REASON_OUT_OF_RANGE,
                           std::format("{}", heading.style_size_tolerance()),
                           surface + ": pdf_heading_hierarchy_options.style_size_tolerance must "
                                     "be in [0, 1)");
  }
  if (heading.has_bookmark_match_threshold() &&
      !(heading.bookmark_match_threshold() >= 0.0 && heading.bookmark_match_threshold() <= 1.0)) {
    return option_rejected("pdf_heading_hierarchy_options.bookmark_match_threshold",
                           OPTION_REJECTION_REASON_OUT_OF_RANGE,
                           std::format("{}", heading.bookmark_match_threshold()),
                           surface + ": pdf_heading_hierarchy_options.bookmark_match_threshold "
                                     "must be in [0, 1]");
  }
  if (auto kw_status = validate_heading_numbering_keywords(heading, surface); !kw_status.ok()) {
    return kw_status;
  }
  const bool has_custom_families = std::ranges::any_of(
      heading.numbering_keywords(),
      [&heading](const auto& entry) {
        return is_declared_custom_heading_family(heading, entry.family());
      });
  if (has_custom_families && !heading.numbering_schemes_raw().empty()) {
    return resolve_custom_heading_scheme_names(heading, surface, nullptr);
  }
  const auto schemes = resolve_numbering_schemes(options, surface);
  if (!schemes.has_value()) return schemes.error();
  return grpc::Status::OK;
}

std::expected<std::vector<pipestream::parse::v1::HeadingNumberingScheme>, grpc::Status>
resolve_numbering_schemes(const pipestream::parse::v1::ConvertDocumentOptions& options,
                          const std::string& surface) {
  std::vector<pipestream::parse::v1::HeadingNumberingScheme> schemes;
  if (!options.has_pdf_heading_hierarchy_options()) return schemes;
  const auto& heading = options.pdf_heading_hierarchy_options();
  const auto invalid = [&surface](std::string_view field,
                                  pipestream::parse::v1::OptionRejectionReason reason,
                                  const std::string& value, const std::string& detail) {
    return std::unexpected(option_rejected(
        "pdf_heading_hierarchy_options." + std::string(field), reason, value,
        surface + ": pdf_heading_hierarchy_options." + detail));
  };
  if (!heading.numbering_schemes().empty() && !heading.numbering_schemes_raw().empty()) {
    return invalid("numbering_schemes_raw", pipestream::parse::v1::OPTION_REJECTION_REASON_CONFLICT,
                   "", "numbering_schemes and numbering_schemes_raw are mutually exclusive");
  }
  const auto add = [&](pipestream::parse::v1::HeadingNumberingScheme scheme,
                       const std::string& as_named) -> std::optional<grpc::Status> {
    if (std::ranges::find(schemes, scheme) != schemes.end()) {
      return option_rejected("pdf_heading_hierarchy_options.numbering_schemes",
                             pipestream::parse::v1::OPTION_REJECTION_REASON_DUPLICATE, as_named,
                             surface + ": pdf_heading_hierarchy_options.numbering_schemes lists '" +
                                 as_named + "' twice");
    }
    schemes.push_back(scheme);
    return std::nullopt;
  };
  for (const int raw : heading.numbering_schemes()) {
    if (raw == pipestream::parse::v1::HEADING_NUMBERING_SCHEME_UNSPECIFIED ||
        !pipestream::parse::v1::HeadingNumberingScheme_IsValid(raw)) {
      return invalid("numbering_schemes", pipestream::parse::v1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                     std::to_string(raw),
                     "numbering_schemes value " + std::to_string(raw) +
                         " is not a known HeadingNumberingScheme");
    }
    const auto scheme = static_cast<pipestream::parse::v1::HeadingNumberingScheme>(raw);
    if (auto error = add(scheme, pipestream::parse::v1::HeadingNumberingScheme_Name(scheme))) {
      return std::unexpected(*error);
    }
  }
  for (const std::string& name : heading.numbering_schemes_raw()) {
    const auto scheme = heading_numbering_scheme_from_name(name);
    if (!scheme.has_value()) {
      return invalid("numbering_schemes_raw",
                     pipestream::parse::v1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, name,
                     "numbering_schemes_raw value '" + name +
                         "' is not a Docling numbering scheme");
    }
    if (auto error = add(*scheme, name)) return std::unexpected(*error);
  }
  return schemes;
}

HeadingOptions heading_options_from(const pipestream::parse::v1::ConvertDocumentOptions& options) {
  HeadingOptions heading;
  if (options.has_do_pdf_heading_hierarchy()) heading.enabled = options.do_pdf_heading_hierarchy();
  if (!options.has_pdf_heading_hierarchy_options()) return heading;
  const auto& requested = options.pdf_heading_hierarchy_options();
  if (requested.has_enabled()) heading.enabled = requested.enabled();
  if (requested.has_use_numbering()) heading.use_numbering = requested.use_numbering();
  if (requested.has_use_style()) heading.use_style = requested.use_style();
  if (requested.has_max_level()) heading.max_level = requested.max_level();
  if (requested.has_style_size_tolerance()) {
    heading.style_size_tolerance = requested.style_size_tolerance();
  }
  if (requested.has_use_bookmarks()) heading.use_bookmarks = requested.use_bookmarks();
  if (requested.has_bookmark_match_threshold()) {
    heading.bookmark_match_threshold = requested.bookmark_match_threshold();
  }
  if (requested.has_use_font_style()) heading.use_font_style = requested.use_font_style();
  for (const auto& entry : requested.numbering_keywords()) {
    std::string_view fam = entry.family();
    while (!fam.empty() && std::isspace(static_cast<unsigned char>(fam.front()))) {
      fam.remove_prefix(1);
    }
    while (!fam.empty() && std::isspace(static_cast<unsigned char>(fam.back()))) {
      fam.remove_suffix(1);
    }
    auto& words = heading.numbering_keywords[std::string(fam)];
    for (const std::string& w : entry.words()) words.push_back(w);
  }
  for (const std::string& w : requested.numbering_number_words()) {
    heading.numbering_number_words.push_back(w);
  }
  const bool has_custom_families = std::ranges::any_of(
      requested.numbering_keywords(),
      [&requested](const auto& entry) {
        return is_declared_custom_heading_family(requested, entry.family());
      });
  std::vector<std::string> custom_names;
  if (has_custom_families &&
      resolve_custom_heading_scheme_names(requested, "heading", &custom_names).ok()) {
    heading.numbering_scheme_names = std::move(custom_names);
  } else if (auto schemes = resolve_numbering_schemes(options, "heading"); schemes.has_value()) {
    heading.numbering_schemes = std::move(*schemes);
  }
  return heading;
}

}  // namespace grparse
