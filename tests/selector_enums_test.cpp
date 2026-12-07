// Proves #325 closed selector typing across gRParse and collector contracts:
// - 9 picture-annotation types work via their oneof arms without field 1;
//   MiscAnnotation.kind remains an open string.
// - Closed document selectors (ChangeRecord, NamedRange, StructuredData,
//   Identifier, TextItemBase.admonition_kind): known sets enum + raw, unknown
//   sets raw only with enum unset.
// - OpenNLP AnalysisEngine across EntitySource, ChunkSource, ParseTree,
//   DependencyAnnotationList, and ModelProvenance.
// - EmbeddingModel: backend_enum (tag 8), pooling_mode (tag 9, only
//   ATTENTION_MASK_MEAN accepted; UNSPECIFIED rejected with INVALID_ARGUMENT),
//   field 5 / "pooling" reserved with no raw string field, and loopback RPC
//   GetServiceInfo capability reporting.
// - Vendored ASR GetServiceInfoResponse.backend_enum and XML MetaDate /
//   MetaIdentifier kind_enum wire round-trips.

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/core/mat.hpp>

#include "../src/embedding_model_validation.h"
#include "../src/selector_types.h"
#include "ai/pipestream/asr/v1/asr_service.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "ai/pipestream/xml/v1/xml.pb.h"
#include "grparse/chunk_embeddings.h"
#include "grparse/confluence_storage.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/page_scheduler.h"
#include "org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
#include "org/apache/opennlp/grpc/v1/opennlp_document.pb.h"
#include "support/check.h"

namespace asrv1 = ai::pipestream::asr::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace opennlp = org::apache::opennlp::grpc::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace xmlv1 = ai::pipestream::xml::v1;

namespace {

using namespace std::chrono_literals;
using grparse_test::require;

template <typename Message>
Message round_trip(const Message& in, const char* label) {
  std::string wire;
  require(in.SerializeToString(&wire), std::string(label) + ": serialize");
  Message out;
  require(out.ParseFromString(wire), std::string(label) + ": parse");
  return out;
}

class FakePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{
        100, 200, {{"ok", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, std::nullopt,
                    grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0)); }
};

class NoopRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override { return {100, 200, {}}; }
};

class StubEmbeddingEngine final : public grparse::EmbeddingEngine {
 public:
  grparse::EmbeddingModelIdentity identity() const override {
    return {
        .model_id = "sentence-transformers/all-MiniLM-L6-v2",
        .revision = "test-revision",
        .backend = "cpu",
        .pooling = "attention-mask-mean",
        .dimensions = 384,
        .max_input_tokens = 256,
        .normalized = true,
    };
  }
  std::size_t max_batch_size() const override { return 4; }
  grpc::Status embed(const std::vector<std::string>& texts,
                     const grparse::EmbeddingCancelled&,
                     grparse::EmbeddingBatchResult* result) override {
    result->model = identity();
    result->vectors.assign(texts.size(), std::vector<float>(384, 0.0F));
    for (auto& vec : result->vectors) vec.front() = 1.0F;
    return grpc::Status::OK;
  }
};

void verify_picture_annotations_without_field_1() {
  docv1::PictureItem picture;
  picture.set_self_ref("#/pictures/0");
  picture.set_label(docv1::DOC_ITEM_LABEL_PICTURE);

  picture.add_annotations()->mutable_description()->set_text("Diagram summary");
  picture.add_annotations()->mutable_classification()->set_provenance("figure-classifier");
  picture.add_annotations()->mutable_molecule()->set_smi("CCO");
  picture.add_annotations()->mutable_tabular_chart()->set_title("Tabular");
  picture.add_annotations()->mutable_line_chart()->set_title("Line");
  picture.add_annotations()->mutable_bar_chart()->set_title("Bar");
  picture.add_annotations()->mutable_stacked_bar_chart()->set_title("StackedBar");
  picture.add_annotations()->mutable_pie_chart()->set_title("Pie");
  picture.add_annotations()->mutable_scatter_chart()->set_title("Scatter");

  auto* misc = picture.add_annotations()->mutable_misc();
  misc->set_kind("custom_upstream_extension");

  docv1::TableItem table;
  table.set_self_ref("#/tables/0");
  table.add_annotations()->mutable_description()->set_text("Table note");

  const auto decoded = round_trip(picture, "PictureItem annotations");
  require(decoded.annotations_size() == 10, "all 9 typed arms + misc survive round-trip");
  require(decoded.annotations(0).has_description() &&
              decoded.annotations(0).description().kind().empty(),
          "DescriptionAnnotation uses oneof arm without kind");
  require(decoded.annotations(1).has_classification() &&
              decoded.annotations(1).classification().kind().empty(),
          "PictureClassificationData uses oneof arm without kind");
  require(decoded.annotations(2).has_molecule() &&
              decoded.annotations(2).molecule().kind().empty(),
          "PictureMoleculeData uses oneof arm without kind");
  require(decoded.annotations(3).has_tabular_chart() &&
              decoded.annotations(3).tabular_chart().kind().empty(),
          "PictureTabularChartData uses oneof arm without kind");
  require(decoded.annotations(4).has_line_chart() &&
              decoded.annotations(4).line_chart().kind().empty(),
          "PictureLineChartData uses oneof arm without kind");
  require(decoded.annotations(5).has_bar_chart() &&
              decoded.annotations(5).bar_chart().kind().empty(),
          "PictureBarChartData uses oneof arm without kind");
  require(decoded.annotations(6).has_stacked_bar_chart() &&
              decoded.annotations(6).stacked_bar_chart().kind().empty(),
          "PictureStackedBarChartData uses oneof arm without kind");
  require(decoded.annotations(7).has_pie_chart() &&
              decoded.annotations(7).pie_chart().kind().empty(),
          "PicturePieChartData uses oneof arm without kind");
  require(decoded.annotations(8).has_scatter_chart() &&
              decoded.annotations(8).scatter_chart().kind().empty(),
          "PictureScatterChartData uses oneof arm without kind");
  require(decoded.annotations(9).has_misc() &&
              decoded.annotations(9).misc().kind() == "custom_upstream_extension",
          "MiscAnnotation.kind stays an open string");

  const auto decoded_table = round_trip(table, "TableItem annotation");
  require(decoded_table.annotations_size() == 1 &&
              decoded_table.annotations(0).has_description() &&
              decoded_table.annotations(0).description().kind().empty(),
          "TableAnnotation description works without field 1");

  docv1::Document doc;
  doc.set_schema_name("docling_document_v2");
  doc.mutable_body()->set_self_ref("#/body");
  doc.mutable_body()->add_children()->set_ref("#/pictures/0");
  *doc.add_pictures() = decoded;
  require(grparse::render_html(doc).contains("Diagram summary"),
          "HTML renderer reads description annotation without kind field");
  require(grparse::render_canonical_json(doc).contains("\"annotations\""),
          "canonical JSON renders picture without annotations.kind");
}

void verify_document_closed_selectors() {
  // ChangeRecord: known + unknown.
  docv1::ChangeRecord known_change;
  known_change.set_id("chg-1");
  grparse::set_change_kind("delete", &known_change);
  const auto rt_change = round_trip(known_change, "known ChangeRecord");
  require(rt_change.kind() == "delete" && rt_change.has_kind_enum() &&
              rt_change.kind_enum() == docv1::CHANGE_KIND_DELETE,
          "ChangeRecord sets both enum and raw for known kind");

  docv1::ChangeRecord unknown_change;
  unknown_change.set_id("chg-2");
  grparse::set_change_kind("move_paragraph", &unknown_change);
  const auto rt_unknown_change = round_trip(unknown_change, "unknown ChangeRecord");
  require(rt_unknown_change.kind() == "move_paragraph" && !rt_unknown_change.has_kind_enum() &&
              rt_unknown_change.kind_enum() == docv1::CHANGE_KIND_UNSPECIFIED,
          "ChangeRecord leaves kind_enum unset for unknown kind");

  // NamedRange: known + unknown.
  docv1::NamedRange db_range;
  db_range.set_name("Orders");
  grparse::set_named_range_kind("database", &db_range);
  const auto rt_range = round_trip(db_range, "known NamedRange");
  require(rt_range.kind() == "database" && rt_range.has_kind_enum() &&
              rt_range.kind_enum() == docv1::NAMED_RANGE_KIND_DATABASE,
          "NamedRange sets both enum and raw for known kind");

  docv1::NamedRange custom_range;
  custom_range.set_name("PivotCache");
  grparse::set_named_range_kind("external_link", &custom_range);
  const auto rt_custom_range = round_trip(custom_range, "unknown NamedRange");
  require(rt_custom_range.kind() == "external_link" && !rt_custom_range.has_kind_enum(),
          "NamedRange leaves kind_enum unset for unknown kind");

  // Identifier: known + unknown.
  docv1::Identifier doi;
  grparse::set_identifier_scheme("doi", &doi);
  doi.set_value("10.1000/182");
  const auto rt_doi = round_trip(doi, "known Identifier");
  require(rt_doi.kind() == "doi" && rt_doi.has_scheme() &&
              rt_doi.scheme() == docv1::IDENTIFIER_SCHEME_DOI,
          "Identifier sets both scheme and raw");

  docv1::Identifier custom_id;
  grparse::set_identifier_scheme("arxiv", &custom_id);
  custom_id.set_value("2401.00001");
  const auto rt_custom_id = round_trip(custom_id, "unknown Identifier");
  require(rt_custom_id.kind() == "arxiv" && !rt_custom_id.has_scheme(),
          "Identifier leaves scheme unset for unknown kind");

  // TextItemBase.admonition_kind: known + unknown + Confluence StorageFold.
  docv1::TextItemBase known_adm;
  grparse::set_admonition_kind("caution", &known_adm);
  const auto rt_adm = round_trip(known_adm, "known TextItemBase admonition");
  require(rt_adm.admonition_kind() == "caution" && rt_adm.has_admonition_kind_enum() &&
              rt_adm.admonition_kind_enum() == docv1::ADMONITION_KIND_CAUTION,
          "TextItemBase sets both admonition_kind_enum and raw");

  docv1::TextItemBase unknown_adm;
  grparse::set_admonition_kind("sidebar", &unknown_adm);
  const auto rt_unknown_adm = round_trip(unknown_adm, "unknown TextItemBase admonition");
  require(rt_unknown_adm.admonition_kind() == "sidebar" &&
              !rt_unknown_adm.has_admonition_kind_enum(),
          "TextItemBase leaves admonition_kind_enum unset for unknown kind");

  const std::string confluence =
      "<ac:structured-macro ac:name=\"note\"><ac:rich-text-body>"
      "<p>Heads up</p></ac:rich-text-body></ac:structured-macro>";
  const auto folded = grparse::parse_confluence_storage(confluence);
  require(folded.success && folded.document.texts_size() == 1 &&
              folded.document.texts(0).text().base().admonition_kind() == "note" &&
              folded.document.texts(0).text().base().admonition_kind_enum() ==
                  docv1::ADMONITION_KIND_NOTE,
          "Confluence parser sets admonition_kind_enum alongside raw");

  // StructuredData: already typed via dialect, raw stays in deprecated kind.
  docv1::StructuredData sd;
  sd.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  const auto rt_sd = round_trip(sd, "StructuredData");
  require(rt_sd.dialect() == docv1::STRUCTURED_DATA_KIND_JSON_LD,
          "StructuredData carries typed StructuredDataKind");
}

void verify_opennlp_analysis_engine() {
  opennlp::EntitySource entity_src;
  grparse::set_analysis_engine("opennlp-me", &entity_src);
  const auto rt_entity = round_trip(entity_src, "EntitySource");
  require(rt_entity.engine() == "opennlp-me" &&
              rt_entity.engine_enum() == opennlp::ANALYSIS_ENGINE_OPENNLP_ME,
          "EntitySource types opennlp-me");

  opennlp::ChunkSource chunk_src;
  grparse::set_analysis_engine("onnx", &chunk_src);
  const auto rt_chunk = round_trip(chunk_src, "ChunkSource");
  require(rt_chunk.engine() == "onnx" && rt_chunk.engine_enum() == opennlp::ANALYSIS_ENGINE_ONNX,
          "ChunkSource types onnx");

  opennlp::ParseTree tree;
  grparse::set_analysis_engine("rules", &tree);
  const auto rt_tree = round_trip(tree, "ParseTree");
  require(rt_tree.engine() == "rules" && rt_tree.engine_enum() == opennlp::ANALYSIS_ENGINE_RULES,
          "ParseTree types rules");

  opennlp::DependencyAnnotationList deps;
  grparse::set_analysis_engine("uax29", &deps);
  const auto rt_deps = round_trip(deps, "DependencyAnnotationList");
  require(rt_deps.engine() == "uax29" && rt_deps.engine_enum() == opennlp::ANALYSIS_ENGINE_UAX29,
          "DependencyAnnotationList types uax29");

  opennlp::ModelProvenance prov;
  grparse::set_analysis_engine("dictionary", &prov);
  const auto rt_prov = round_trip(prov, "ModelProvenance known");
  require(rt_prov.engine() == "dictionary" &&
              rt_prov.engine_enum() == opennlp::ANALYSIS_ENGINE_DICTIONARY,
          "ModelProvenance types dictionary");

  opennlp::ModelProvenance custom_prov;
  grparse::set_analysis_engine("spacy-custom", &custom_prov);
  const auto rt_custom_prov = round_trip(custom_prov, "ModelProvenance unknown");
  require(rt_custom_prov.engine() == "spacy-custom" && !rt_custom_prov.has_engine_enum() &&
              rt_custom_prov.engine_enum() == opennlp::ANALYSIS_ENGINE_UNSPECIFIED,
          "unknown OpenNLP engine sets raw only and leaves engine_enum unset");
}

void verify_embedding_model_and_loopback() {
  const auto* desc = parsev1::EmbeddingModel::descriptor();
  require(desc->FindFieldByNumber(5) == nullptr && desc->FindFieldByName("pooling") == nullptr &&
              desc->FindFieldByName("pooling_raw") == nullptr,
          "EmbeddingModel removed field 5 pooling with no raw companion");
  require(desc->IsReservedNumber(5) && desc->IsReservedName("pooling"),
          "EmbeddingModel reserves tag 5 and name pooling");
  require(desc->FindFieldByNumber(8) != nullptr &&
              desc->FindFieldByNumber(8)->name() == "backend_enum",
          "EmbeddingModel.backend_enum sits at tag 8");
  require(desc->FindFieldByNumber(9) != nullptr &&
              desc->FindFieldByNumber(9)->name() == "pooling_mode",
          "EmbeddingModel.pooling_mode sits at tag 9");

  parsev1::EmbeddingModel valid;
  valid.set_model_id("sentence-transformers/all-MiniLM-L6-v2");
  valid.set_revision("rev");
  valid.set_backend("openvino");
  valid.set_backend_enum(parsev1::EMBEDDING_BACKEND_OPENVINO);
  valid.set_pooling_mode(parsev1::EMBEDDING_POOLING_ATTENTION_MASK_MEAN);
  require(grparse::validate_embedding_model(valid).ok(),
          "ATTENTION_MASK_MEAN and matching backend_enum pass validation");

  parsev1::EmbeddingModel missing_pooling = valid;
  missing_pooling.clear_pooling_mode();
  require(grparse::validate_embedding_model(missing_pooling).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "unset pooling_mode rejected as INVALID_ARGUMENT");

  parsev1::EmbeddingModel unspecified_pooling = valid;
  unspecified_pooling.set_pooling_mode(parsev1::EMBEDDING_POOLING_UNSPECIFIED);
  require(grparse::validate_embedding_model(unspecified_pooling).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "UNSPECIFIED pooling_mode rejected as INVALID_ARGUMENT");

  parsev1::EmbeddingModel out_of_range = valid;
  out_of_range.set_pooling_mode(static_cast<parsev1::EmbeddingPooling>(99));
  require(grparse::validate_embedding_model(out_of_range).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "unknown pooling_mode enum value rejected as INVALID_ARGUMENT");

  parsev1::EmbeddingModel conflict = valid;
  conflict.set_backend("tensorrt");
  require(grparse::validate_embedding_model(conflict).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "conflicting backend_enum vs backend rejected as INVALID_ARGUMENT");

  // Loopback GetServiceInfo reports typed EmbeddingModel via ChunkEmbedder.
  NoopRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 1, 1, 1, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakePageSource>();
      });
  grparse::EmbeddingConfig emb_cfg;
  emb_cfg.backend = grparse::EmbeddingBackend::cpu;
  emb_cfg.max_batch_size = 4;
  grparse::DocumentParserService service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}), {},
      grparse::RepairOptions{}, std::make_shared<StubEmbeddingEngine>(), emb_cfg);

  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  require(server && port > 0, "loopback server started");

  auto stub = parsev1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + 5s);
  parsev1::GetServiceInfoResponse info;
  const grpc::Status status = stub->GetServiceInfo(&ctx, {}, &info);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();

  require(status.ok() && info.embeddings().available(), "GetServiceInfo reports embeddings");
  const auto& model = info.embeddings().model();
  require(model.backend() == "cpu" && model.has_backend_enum() &&
              model.backend_enum() == parsev1::EMBEDDING_BACKEND_CPU &&
              model.has_pooling_mode() &&
              model.pooling_mode() == parsev1::EMBEDDING_POOLING_ATTENTION_MASK_MEAN,
          "loopback GetServiceInfo carries typed backend_enum and pooling_mode");
}

void verify_vendored_asr_and_xml_contracts() {
  asrv1::GetServiceInfoResponse asr_known;
  asr_known.set_backend("cuda");
  asr_known.set_backend_enum(asrv1::COMPUTE_BACKEND_CUDA);
  const auto rt_asr = round_trip(asr_known, "ASR known backend");
  require(rt_asr.backend() == "cuda" && rt_asr.has_backend_enum() &&
              rt_asr.backend_enum() == asrv1::COMPUTE_BACKEND_CUDA,
          "ASR GetServiceInfoResponse round-trips backend_enum");

  asrv1::GetServiceInfoResponse asr_unknown;
  asr_unknown.set_backend("rocm");
  const auto rt_asr_unknown = round_trip(asr_unknown, "ASR unknown backend");
  require(rt_asr_unknown.backend() == "rocm" && !rt_asr_unknown.has_backend_enum(),
          "ASR unknown backend keeps raw only");

  xmlv1::MetaDate date_known;
  date_known.set_kind("epub");
  date_known.set_kind_enum(xmlv1::META_DATE_KIND_EPUB);
  const auto rt_date = round_trip(date_known, "XML known MetaDate");
  require(rt_date.kind() == "epub" && rt_date.has_kind_enum() &&
              rt_date.kind_enum() == xmlv1::META_DATE_KIND_EPUB,
          "XML MetaDate round-trips kind_enum");

  xmlv1::MetaDate date_unknown;
  date_unknown.set_kind("preprint");
  const auto rt_date_unknown = round_trip(date_unknown, "XML unknown MetaDate");
  require(rt_date_unknown.kind() == "preprint" && !rt_date_unknown.has_kind_enum(),
          "XML unknown MetaDate keeps raw only");

  xmlv1::MetaIdentifier id_known;
  id_known.set_kind("publisher-id");
  id_known.set_kind_enum(xmlv1::META_IDENTIFIER_KIND_PUBLISHER_ID);
  id_known.set_value("art-1");
  const auto rt_xml_id = round_trip(id_known, "XML known MetaIdentifier");
  require(rt_xml_id.kind() == "publisher-id" && rt_xml_id.has_kind_enum() &&
              rt_xml_id.kind_enum() == xmlv1::META_IDENTIFIER_KIND_PUBLISHER_ID,
          "XML MetaIdentifier round-trips kind_enum");

  xmlv1::MetaIdentifier id_unknown;
  id_unknown.set_kind("handle");
  id_unknown.set_value("1234/5");
  const auto rt_xml_id_unknown = round_trip(id_unknown, "XML unknown MetaIdentifier");
  require(rt_xml_id_unknown.kind() == "handle" && !rt_xml_id_unknown.has_kind_enum(),
          "XML unknown MetaIdentifier keeps raw only");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("selector-enums-test", "passed", {
      verify_picture_annotations_without_field_1,
      verify_document_closed_selectors,
      verify_opennlp_analysis_engine,
      verify_embedding_model_and_loopback,
      verify_vendored_asr_and_xml_contracts,
  });
}
