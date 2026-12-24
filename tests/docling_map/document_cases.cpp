// The document itself: its identity, its status and what is said about it.

#include "cases.h"
#include "common.h"

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

void verify_fresh_mapper_builds_valid_skeleton() {
  grparse::DoclingMapper mapper;
  const docv1::Document& document = mapper.document();
  require(document.schema_name() == "docling_document_v2",
          "fresh document carries the docling v2 schema name");
  require(document.version() == "1.10.0",
          "fresh document carries the mirrored schema version");
  require(document.body().self_ref() == "#/body" &&
              document.furniture().self_ref() == "#/furniture",
          "fresh document has body and furniture roots");
  require(!mapper.finished(), "mapper is not finished before RenderStatus");
  require(grparse::docling_integrity_errors(document).empty(),
          "empty document is well formed");
}

void verify_document_info_maps_identity_and_pages() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  const docv1::Document& document = mapper.document();
  require(document.name() == "report.docx",
          "document name falls back to the document id");
  require(document.origin().filename() == "report.docx",
          "origin filename echoes the document id");
  require(document.origin().mimetype() ==
              "application/vnd.openxmlformats-officedocument"
              ".wordprocessingml.document",
          "docx extension resolves to its mimetype");
  require(document.pages().size() == 2,
          "one PageItem per page rectangle");
  require(document.pages().at(1).page_no() == 1 &&
              document.pages().at(1).size().width() == 12240.0 &&
              document.pages().at(1).size().height() == 15840.0,
          "page one keeps its twips size under one-based numbering");
  require(document.pages().at(2).page_no() == 2,
          "page two is numbered from its zero-based index plus one");
}

void verify_unknown_extension_falls_back_to_octet_stream() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  event.mutable_document_info()->set_source_format("weird");
  mapper.consume(event);
  require(mapper.document().origin().mimetype() == "application/octet-stream",
          "unknown source format maps to application/octet-stream");
}

void verify_status_finishes_and_keeps_warnings() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::RenderStatus* status = event.mutable_status();
  status->set_state(officev1::RenderStatus::STATE_OK);
  status->add_warnings("substituted font");
  mapper.consume(event);
  require(mapper.finished(), "RenderStatus finishes the stream");
  require(mapper.warnings().size() == 1 &&
              mapper.warnings()[0] == "substituted font",
          "terminal warnings are kept verbatim");
}

void verify_unset_event_is_ignored() {
  grparse::DoclingMapper mapper;
  mapper.consume(officev1::StreamPagesResponse());
  require(!mapper.finished() && mapper.document().texts_size() == 0,
          "an EVENT_NOT_SET response changes nothing");
}

void verify_metadata_maps_name_language_and_fields() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::DocumentMetadata* meta = event.mutable_metadata();
  meta->set_title("Quarterly Report");
  meta->set_author("Ada");
  meta->add_keywords("finance");
  meta->add_keywords("q3");
  meta->set_language("en-US");
  meta->set_description("Board pack, final");
  meta->set_category("Board papers");
  (*meta->mutable_statistics())["NonWhitespaceCharacterCount"] = 5600;
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require(document.name() == "Quarterly Report",
          "the stored title names the document");
  const docv1::DocumentMeta& source_meta = document.source_meta();
  require(source_meta.authors_size() == 1 && source_meta.authors(0) == "Ada",
          "the author is typed on the document metadata");
  require(source_meta.keywords_size() == 2 &&
              source_meta.keywords(1) == "q3",
          "keywords keep their order");
  require(source_meta.statistics().characters() == 5600,
          "a character count without whitespace fills the counter when the "
          "count with whitespace is absent");
  require(source_meta.user_properties_size() == 2 &&
              source_meta.user_properties(0).name() == "description" &&
              source_meta.user_properties(0).text() == "Board pack, final",
          "the description rides as a text property");
  require(source_meta.user_properties(1).name() == "category" &&
              source_meta.user_properties(1).text() == "Board papers",
          "the category rides as a text property");
  require(document.body().meta().keywords().values_size() == 2,
          "keywords also reach the body keywords field");
  const docv1::LanguageMetaField& language = document.body().meta().language();
  require(language.code_raw() == "en-US",
          "the raw language tag is preserved");
  require(language.code() == docv1::HUMAN_LANGUAGE_LABEL_EN,
          "the primary subtag parses to the typed language label");
}

void verify_take_moves_the_document_out() {
  grparse::DoclingMapper mapper;
  mapper.consume(paragraph_event("kept"));
  docv1::Document taken = mapper.take();
  require(taken.texts_size() == 1 &&
              taken.texts(0).text().base().text() == "kept",
          "take() hands over the accumulated document");
}

// The wire says whether an instant was stored at all. One that was stored
// is kept, also when it is the epoch itself; one that was not stays unset
// on the Document and never reads as 1970.
void verify_a_stored_epoch_is_kept_and_an_unset_one_stays_unset() {
  {
    grparse::DoclingMapper mapper;
    officev1::StreamPagesResponse event;
    officev1::DocumentMetadata* meta = event.mutable_metadata();
    meta->set_created_epoch_ms(0);
    meta->set_modified_epoch_ms(0);
    meta->set_printed_epoch_ms(0);
    mapper.consume(event);
    officev1::StreamPagesResponse comment_event;
    comment_event.mutable_comment()->set_text("stored at the epoch");
    comment_event.mutable_comment()->set_char_start(-1);
    comment_event.mutable_comment()->set_epoch_ms(0);
    mapper.consume(comment_event);
    officev1::StreamPagesResponse change_event;
    change_event.mutable_tracked_change()->set_kind_name("Insert");
    change_event.mutable_tracked_change()->set_epoch_ms(0);
    mapper.consume(change_event);
    mapper.consume(status_event());
    const docv1::Document& document = mapper.document();
    const docv1::DocumentMeta& meta_out = document.source_meta();
    require(meta_out.has_created() && meta_out.created().seconds() == 0,
            "a creation instant stored as the epoch is kept");
    require(meta_out.has_modified() && meta_out.has_printed(),
            "so are the modification and print instants");
    require(document.texts_size() == 1 &&
                document.texts(0).text().base().comment_meta().has_timestamp(),
            "a comment stored at the epoch keeps its timestamp");
    require(document.changes_size() == 1 && document.changes(0).has_timestamp(),
            "a tracked change stored at the epoch keeps its timestamp");
  }
  {
    grparse::DoclingMapper mapper;
    officev1::StreamPagesResponse event;
    event.mutable_metadata()->set_title("No instants");
    mapper.consume(event);
    officev1::StreamPagesResponse comment_event;
    comment_event.mutable_comment()->set_text("undated");
    comment_event.mutable_comment()->set_char_start(-1);
    mapper.consume(comment_event);
    officev1::StreamPagesResponse change_event;
    change_event.mutable_tracked_change()->set_kind_name("Insert");
    mapper.consume(change_event);
    mapper.consume(status_event());
    const docv1::Document& document = mapper.document();
    const docv1::DocumentMeta& meta_out = document.source_meta();
    require(!meta_out.has_created() && !meta_out.has_modified() && !meta_out.has_printed(),
            "an instant the wire does not carry stays unset on the Document");
    require(!document.texts(0).text().base().comment_meta().has_timestamp(),
            "an undated comment has no timestamp");
    require(!document.changes(0).has_timestamp(), "an undated change has no timestamp");
  }
}

}  // namespace docling_map_test
