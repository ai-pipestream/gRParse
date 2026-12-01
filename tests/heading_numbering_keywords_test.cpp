// Proves HeadingHierarchyOptions.numbering_keywords (#390): proto tags and
// absence of *_raw on family, wire round-trip, validation of built-in vs
// custom/reserved families and number words, and non-English heading level
// inference through infer_heading_hierarchy.

#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>

#include "../src/source_parse.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/heading_hierarchy.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;

constexpr const char* kSurface = "ConvertSource";

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "expected INVALID_ARGUMENT, got " + status.error_message());
  google::rpc::Status rich;
  require(rich.ParseFromString(status.error_details()), "error_details is a google.rpc.Status");
  require(rich.details_size() == 1, "one OptionRejection detail");
  parsev1::OptionRejection rejection;
  require(rich.details(0).UnpackTo(&rejection), "detail is OptionRejection");
  return rejection;
}

void add_header(docv1::Document* doc, const std::string& ref, const std::string& text, double top,
                double height) {
  docv1::SectionHeaderItem* item = doc->add_texts()->mutable_section_header();
  item->mutable_base()->set_self_ref(ref);
  item->mutable_base()->set_text(text);
  docv1::ProvenanceItem* prov = item->mutable_base()->add_prov();
  prov->set_page_no(1);
  docv1::BoundingBox* bbox = prov->mutable_bbox();
  bbox->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  bbox->set_l(50.0);
  bbox->set_r(400.0);
  bbox->set_t(top);
  bbox->set_b(top + height);
}

void verify_proto_wire_round_trip() {
  const auto* kw_desc = parsev1::HeadingNumberingKeywords::descriptor();
  require(kw_desc->FindFieldByName("family") != nullptr &&
              kw_desc->FindFieldByName("family")->number() == 1 &&
              kw_desc->FindFieldByName("family_raw") == nullptr,
          "HeadingNumberingKeywords has family = 1 and no *_raw");
  const auto* h_desc = parsev1::HeadingHierarchyOptions::descriptor();
  require(h_desc->FindFieldByNumber(11)->name() == "numbering_keywords" &&
              h_desc->FindFieldByNumber(12)->name() == "numbering_number_words",
          "HeadingHierarchyOptions places numbering_keywords at 11 and numbering_number_words at 12");

  parsev1::HeadingHierarchyOptions original;
  auto* kw = original.add_numbering_keywords();
  kw->set_family("chapter");
  kw->add_words("Kapitel");
  kw->add_words("Chapitre");
  original.add_numbering_number_words("eins");
  original.add_numbering_number_words("un");

  std::string bytes;
  require(original.SerializeToString(&bytes), "HeadingHierarchyOptions serializes");
  parsev1::HeadingHierarchyOptions decoded;
  require(decoded.ParseFromString(bytes), "HeadingHierarchyOptions parses");
  require(decoded.numbering_keywords_size() == 1 &&
              decoded.numbering_keywords(0).family() == "chapter" &&
              decoded.numbering_keywords(0).words_size() == 2 &&
              decoded.numbering_keywords(0).words(0) == "Kapitel" &&
              decoded.numbering_keywords(0).words(1) == "Chapitre",
          "numbering_keywords round-trips over protobuf");
  require(decoded.numbering_number_words_size() == 2 &&
              decoded.numbering_number_words(0) == "eins" &&
              decoded.numbering_number_words(1) == "un",
          "numbering_number_words round-trips over protobuf");
}

void verify_validation_rules() {
  for (const char* builtin : {"part", "chapter", "division", "subdivision", "article"}) {
    parsev1::ConvertDocumentOptions options;
    auto* entry = options.mutable_pdf_heading_hierarchy_options()->add_numbering_keywords();
    entry->set_family(builtin);
    entry->add_words("lokal");
    require(grparse::validate_options(options, kSurface).ok(),
            std::string("built-in family '") + builtin +
                "' is accepted without numbering_schemes_raw");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    auto* entry = heading->add_numbering_keywords();
    entry->set_family("unknown_fam");
    entry->add_words("foo");
    const auto rej = rejection_of(grparse::validate_options(options, kSurface));
    require(rej.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rej.option_path() == "pdf_heading_hierarchy_options.numbering_keywords",
            "undeclared non-builtin family is rejected as UNKNOWN_VALUE");
  }

  for (const char* reserved :
       {"roman_u", "arabic", "alpha_u", "alpha_l", "roman_l", "dotted"}) {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    heading->add_numbering_schemes_raw(reserved);
    auto* entry = heading->add_numbering_keywords();
    entry->set_family(reserved);
    entry->add_words("x");
    const auto rej = rejection_of(grparse::validate_options(options, kSurface));
    require(rej.reason() == parsev1::OPTION_REJECTION_REASON_INVALID &&
                rej.option_path() == "pdf_heading_hierarchy_options.numbering_keywords",
            std::string("numeral scheme '") + reserved + "' cannot be used as a keyword family");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* entry = options.mutable_pdf_heading_hierarchy_options()->add_numbering_keywords();
    entry->set_family("   ");
    entry->add_words("x");
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_INVALID,
            "blank family is rejected");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    auto* e1 = heading->add_numbering_keywords();
    e1->set_family("chapter");
    e1->add_words("Kapitel");
    auto* e2 = heading->add_numbering_keywords();
    e2->set_family("chapter");
    e2->add_words("Chapitre");
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_DUPLICATE,
            "duplicate family entries are rejected");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* entry = options.mutable_pdf_heading_hierarchy_options()->add_numbering_keywords();
    entry->set_family("chapter");
    entry->add_words("   ");
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_INVALID,
            "empty keyword word is rejected");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    auto* e1 = heading->add_numbering_keywords();
    e1->set_family("part");
    e1->add_words("Kapitel");
    auto* e2 = heading->add_numbering_keywords();
    e2->set_family("chapter");
    e2->add_words("kapitel");
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_DUPLICATE,
            "case-colliding word across two families is rejected");
  }

  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_pdf_heading_hierarchy_options()->add_numbering_number_words("");
    const auto rej = rejection_of(grparse::validate_options(options, kSurface));
    require(rej.reason() == parsev1::OPTION_REJECTION_REASON_INVALID &&
                rej.option_path() == "pdf_heading_hierarchy_options.numbering_number_words",
            "empty number word is rejected");
  }

  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    auto* tytul = heading->add_numbering_keywords();
    tytul->set_family("tytul");
    tytul->add_words("tytuł");
    auto* art = heading->add_numbering_keywords();
    art->set_family("article");
    art->add_words("art.");
    heading->add_numbering_schemes_raw("tytul");
    heading->add_numbering_schemes_raw("article");
    heading->add_numbering_schemes_raw("arabic");
    require(grparse::validate_options(options, kSurface).ok(),
            "custom family listed in numbering_schemes_raw is accepted");

    heading->add_numbering_schemes_raw("tytul");
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_DUPLICATE,
            "duplicate custom family in numbering_schemes_raw is rejected");
  }
}

void verify_non_english_hierarchy_inference() {
  parsev1::ConvertDocumentOptions options;
  auto* h = options.mutable_pdf_heading_hierarchy_options();
  h->set_enabled(true);
  h->set_use_style(false);
  auto* part_kw = h->add_numbering_keywords();
  part_kw->set_family("part");
  part_kw->add_words("dział");
  auto* chap_kw = h->add_numbering_keywords();
  chap_kw->set_family("chapter");
  chap_kw->add_words("Kapitel");
  chap_kw->add_words("Chapitre");
  auto* art_kw = h->add_numbering_keywords();
  art_kw->set_family("article");
  art_kw->add_words("art.");
  h->add_numbering_number_words("eins");
  h->add_numbering_number_words("pierwszy");
  h->add_numbering_schemes_raw("part");
  h->add_numbering_schemes_raw("chapter");
  h->add_numbering_schemes_raw("article");

  require(grparse::validate_options(options, kSurface).ok(), "options validate");
  grparse::HeadingOptions resolved = grparse::heading_options_from(options);
  resolved.geometry_collectors.clear();

  docv1::Document doc;
  add_header(&doc, "#/texts/0", "DZIAŁ PIERWSZY", 100.0, 20.0);
  add_header(&doc, "#/texts/1", "Kapitel 1 Einführung", 140.0, 20.0);
  add_header(&doc, "#/texts/2", "Kapitel eins Grundlagen", 180.0, 20.0);
  add_header(&doc, "#/texts/3", "Chapitre II Context", 220.0, 20.0);
  add_header(&doc, "#/texts/4", "Art. 5 Scope", 260.0, 20.0);
  add_header(&doc, "#/texts/5", "Art.5 Detail", 300.0, 20.0);
  add_header(&doc, "#/texts/6", "Art. Deco", 340.0, 20.0);

  grparse::infer_heading_hierarchy(&doc, resolved);
  require(doc.texts(0).section_header().level() == 1, "DZIAŁ PIERWSZY -> level 1 (part)");
  require(doc.texts(1).section_header().level() == 2, "Kapitel 1 -> level 2 (chapter)");
  require(doc.texts(2).section_header().level() == 2,
          "Kapitel eins -> level 2 (chapter + number word)");
  require(doc.texts(3).section_header().level() == 2, "Chapitre II -> level 2 (chapter + Roman)");
  require(doc.texts(4).section_header().level() == 3, "Art. 5 -> level 3 (article)");
  require(doc.texts(5).section_header().level() == 3,
          "Art.5 -> level 3 (abbreviation dot without space)");
  require(doc.texts(6).section_header().level() == 1,
          "Art. Deco does not match without enumerator (use_style=false)");
}

void verify_custom_family_precedence() {
  parsev1::ConvertDocumentOptions options;
  auto* h = options.mutable_pdf_heading_hierarchy_options();
  h->set_enabled(true);
  h->set_use_style(false);
  auto* tytul = h->add_numbering_keywords();
  tytul->set_family("tytul");
  tytul->add_words("tytuł");
  auto* rozdzial = h->add_numbering_keywords();
  rozdzial->set_family("rozdzial");
  rozdzial->add_words("rozdział");
  h->add_numbering_schemes_raw("tytul");
  h->add_numbering_schemes_raw("rozdzial");
  h->add_numbering_schemes_raw("arabic");

  require(grparse::validate_options(options, kSurface).ok(), "custom families validate");
  grparse::HeadingOptions resolved = grparse::heading_options_from(options);
  resolved.geometry_collectors.clear();

  docv1::Document doc;
  add_header(&doc, "#/texts/0", "Tytuł I Zasady", 100.0, 20.0);
  add_header(&doc, "#/texts/1", "ROZDZIAŁ 2 Przepisy", 140.0, 20.0);
  add_header(&doc, "#/texts/2", "1. Definicje", 180.0, 20.0);
  add_header(&doc, "#/texts/3", "1.1 Pojęcia", 220.0, 20.0);

  grparse::infer_heading_hierarchy(&doc, resolved);
  require(doc.texts(0).section_header().level() == 1, "tytul at pos 0 -> level 1");
  require(doc.texts(1).section_header().level() == 2, "rozdzial at pos 1 -> level 2");
  require(doc.texts(2).section_header().level() == 3, "arabic at pos 2 -> level 3");
  require(doc.texts(3).section_header().level() == 4, "arabic 1.1 -> level 4");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("heading-numbering-keywords", "ok", {
      verify_proto_wire_round_trip,
      verify_validation_rules,
      verify_non_english_hierarchy_inference,
      verify_custom_family_precedence,
  });
}
