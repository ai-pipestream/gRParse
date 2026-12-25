#include "source_parse.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/base64.h"
#include "grparse/content_sniff.h"
#include "grparse/data_totals.h"
#include "grparse/document_merge.h"
#include "grparse/document_passwords.h"
#include "grparse/input_format.h"
#include "grparse/lighton_ocr.h"
#include "grparse/ocr_preset_policy.h"
#include "grparse/pdf_catalog.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/schema_version.h"
#include "grparse/vlm_convert.h"
#include "form_field_keying.h"
#include "model_pass_report.h"
#include "parse_support.h"
#include "source_parse/collector_plan.h"
#include "source_parse/cv_collector.h"
#include "source_parse/option_checks.h"
#include "source_parse/parse_inputs.h"
#include "source_parse/post_merge.h"
#include "storage/connectors.h"
#include "structure_validation.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// Stamps the origin's mimetype and what it rests on: the request's own
// content type first, the bytes next, the name last (content_sniff.h).
void stamp_origin_mimetype(const std::string& declared_content_type,
                           const std::string& bytes, const fs::path& filename,
                           pipestream::document::v1::DocumentOrigin* origin) {
  const MimetypeResolution resolved = resolve_mimetype(declared_content_type, bytes, filename);
  origin->set_mimetype(resolved.mimetype);
  origin->set_mimetype_evidence(resolved.evidence);
  if (resolved.evidence == "magic") {
    data_counters().mimetypes_sniffed.fetch_add(1, std::memory_order_relaxed);
    data_log("origin " + filename.string() + " mimetype " + resolved.mimetype +
             " from the bytes");
  }
}

// What one FileSource's base64 payload decodes to (three bytes per four
// characters, rounded up).
uint64_t decoded_file_bytes(const pipestream::parse::v1::FileSource& file) {
  return file.base64_string().size() / 4 * 3 + 3;
}

// The document every collector's output merges into, additively and in plan
// order. It carries identity and nothing else: the schema name and version
// name the wire schema minor this repo currently mirrors, and must match
// what every other producer stamps on its documents.
pipestream::document::v1::Document base_document(const std::string& bytes,
                                                 const fs::path& requested_name) {
  pipestream::document::v1::Document base;
  base.set_schema_name(kWireSchemaName);
  base.set_version(kUpstreamSchemaVersion);
  base.set_name(requested_name.filename().string());
  auto* origin = base.mutable_origin();
  origin->set_filename(requested_name.filename().string());
  // A FileSource declares no content type; the bytes speak before the name.
  // The resolved type is the origin's and, below, the routing's and every
  // dialed collector's: what the bytes are is decided once.
  stamp_origin_mimetype(std::string(), bytes, requested_name, origin);
  origin->set_binary_hash(content_hash(bytes));
  // The stamp is the service's own claim: attributed like any other, and
  // ranked above every collector's, so no collector's idea of the
  // filename or the hash displaces what the request said.
  pipestream::document::v1::CollectorSource stamp;
  stamp.set_collector("grparse");
  claim_fields(origin, stamp);
  auto* stamp_claim = base.add_claims();
  *stamp_claim->mutable_source() = stamp;
  *stamp_claim->mutable_origin() = *origin;
  stamp_claim->mutable_origin()->clear_field_sources();
  base.mutable_body()->set_self_ref("#/body");
  base.mutable_body()->set_content_layer(pipestream::document::v1::CONTENT_LAYER_BODY);
  base.mutable_furniture()->set_self_ref("#/furniture");
  base.mutable_furniture()->set_content_layer(
      pipestream::document::v1::CONTENT_LAYER_FURNITURE);
  return base;
}

// The status a parse whose every collector failed reports: the first
// failure's code, and every failure's message keyed by its collector.
grpc::Status all_failed_status(const CoordinatorResult& result) {
  const auto& first = result.failures.front();
  std::string message;
  for (const auto& failure : result.failures) {
    if (!message.empty()) message += "; ";
    message += std::string(collector_name(failure.id)) + ": " + failure.error;
  }
  return grpc::Status(first.code, message);
}

}  // namespace

bool s3_source_verify_ssl(const pipestream::parse::v1::S3Source& source) {
  return !source.has_verify_ssl() || source.verify_ssl();
}

uint64_t decoded_source_bytes(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::Source>& sources) {
  uint64_t total = 0;
  for (const auto& source : sources) {
    if (source.has_file()) total += decoded_file_bytes(source.file());
  }
  return total;
}

grpc::Status ParseCall::read_passwords(DocumentPasswords* passwords) const {
  if (context_ != nullptr) return read_document_passwords(*context_, passwords);
  *passwords = passwords_;
  return grpc::Status::OK;
}

grpc::Status parse_source(const ParseCall& call,
                          const pipestream::parse::v1::ConvertDocumentRequest& request,
                          PageScheduler& scheduler,
                          const std::shared_ptr<CollectorEndpoints>& collectors,
                          const std::optional<RepairOptions>& server_repair,
                          const SourceAdmission& admission, const std::string& surface,
                          SourceParse* parsed) {
  const auto& sources = request.sources();
  if (sources.size() != 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + " currently accepts exactly one source");
  }
  if (sources.Get(0).has_file()) {
    parsed->doctype = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                       sources.Get(0).file().filename());
  }
  // The target policy is checked before any work, so a refused target never
  // costs a fetch or a conversion.
  if (grpc::Status target = storage::check_target_allowed(request.target()); !target.ok()) {
    return target;
  }
  const grpc::Status option_status = validate_options(request.options(), surface);
  if (!option_status.ok()) return option_status;
  if (auto remote = validate_remote_services(request.options(), collectors.get(), surface);
      !remote.ok()) {
    return remote;
  }
  static const ChartExtractionPolicy kDefaultChartPolicy = default_chart_extraction_policy();
  auto chart_extraction = resolve_chart_extraction(
      request.options(), collectors != nullptr ? collectors->chart_policy() : kDefaultChartPolicy,
      surface);
  if (!chart_extraction.has_value()) return chart_extraction.error();
  {
    static const OcrPresetPolicy& kDefaultOcrPolicy = default_ocr_preset_policy();
    const OcrPresetPolicy& ocr_policy =
        collectors != nullptr ? collectors->ocr_policy() : kDefaultOcrPolicy;
    // A name and policy gate only: every kind this server runs is the one
    // RapidOCR set, which reads Chinese and English whatever the preset's
    // lang says, so the resolved preset selects nothing further
    // (ocr_preset_policy.h); a preset that names languages is one of the
    // options the response reports as not applied.
    auto ocr = ocr_policy.resolve(request.options(), surface);
    if (!ocr.has_value()) return ocr.error();
    parsed->option_notices = option_notices(request.options(), *ocr);
  }
  auto picture_description =
      request_picture_description_call(request.options(), *chart_extraction, surface);
  if (!picture_description.has_value()) return picture_description.error();
  // The structural repairs a request opts into join the server's repair
  // pass; the validation runs once the document is final.
  const StructureRequest structure = StructureRequest::from(request.options());
  const std::optional<RepairOptions> repair = repair_for_request(server_repair, structure);
  // Candidate passwords for an encrypted document come from the call's
  // metadata only; see document_passwords.h.
  DocumentPasswords passwords;
  if (const grpc::Status read = call.read_passwords(&passwords); !read.ok()) {
    return grpc::Status(read.error_code(), surface + ": " + read.error_message());
  }
  // A storage or plugin source resolves to the one document it names; a
  // FileSource passes through. This runs on the conversion's worker, so the
  // blocking fetch never holds a gRPC event thread. Everything above that
  // can refuse the request without its bytes has run, and the source policy
  // runs here, so a refused request never waits for a fetch slot or
  // downloads anything.
  if (grpc::Status allowed = storage::check_source_allowed(sources.Get(0), "sources[0]");
      !allowed.ok()) {
    return allowed;
  }
  pipestream::parse::v1::FileSource resolved_file;
  const bool remote_source = !sources.Get(0).has_file();
  {
    // Admission charged a remote source for its request alone. Until the
    // fetch returns, the body it downloads is bounded only by the number of
    // fetches running at once, so the fetch holds a slot, and keeps it until
    // the fetched copy is charged.
    RemoteFetchSlots::Slot slot;
    if (remote_source && admission.fetch_slots != nullptr) {
      slot = admission.fetch_slots->acquire([&call] { return call.cancelled(); });
      if (!slot.held()) {
        return grpc::Status(grpc::StatusCode::CANCELLED,
                            surface + ": request cancelled while waiting for a remote fetch "
                                      "slot (GRPARSE_REMOTE_FETCH_CONCURRENCY)");
      }
    }
    if (grpc::Status resolved =
            storage::resolve_source(sources.Get(0), "sources[0]", &resolved_file);
        !resolved.ok()) {
      return resolved;
    }
    if (remote_source) {
      // The parse holds the fetched document twice over: the base64 copy in
      // the resolved FileSource and the bytes it decodes to, the same pair
      // an inline source is charged for on admission.
      const uint64_t held =
          resolved_file.base64_string().size() + decoded_file_bytes(resolved_file);
      std::optional<InflightCharge> charge = InflightCharge::acquire(admission.inflight, held);
      if (!charge.has_value()) {
        return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                            surface + ": the fetched sources[0] (" + std::to_string(held) +
                                " bytes held) would take in-flight document bytes past "
                                "GRPARSE_MAX_INFLIGHT_BYTES");
      }
      parsed->fetched_charge = std::move(*charge);
    }
  }
  if (remote_source) {
    parsed->doctype = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                       resolved_file.filename());
  }
  try {
    const auto& source = resolved_file;
    auto bytes = std::make_shared<const std::string>(decode_base64(source.base64_string()));
    // A nameless upload gets a name that declares nothing, so the bytes
    // decide its type and route rather than a made-up extension.
    const fs::path requested_name = source.filename().empty() ? "document" : fs::path(source.filename()).filename();
    if (const auto encrypted = encrypted_office_document(*bytes);
        encrypted.has_value() && passwords.empty()) {
      // The same verdict the PDF path gives for an encrypted PDF (see
      // page_source_session.cpp): INVALID_ARGUMENT whose message carries the
      // backend contract's load status by name, so a client branches on one
      // token whatever the format, with the evidence in parentheses after it.
      // With candidate passwords the office collector tries them, and a
      // document none of them opens fails with the same token there.
      return grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          surface + ": could not load " + requested_name.string() + ": " +
              ai::protomolt::parse::pdf::v1::LoadStatus_Name(
                  ai::protomolt::parse::pdf::v1::LOAD_STATUS_PASSWORD_REQUIRED) +
              " (password-protected " + encrypted->format + ": " + encrypted->evidence +
              "; it cannot be read without the password)");
    }
    pipestream::document::v1::Document base = base_document(*bytes, requested_name);
    parsed->doctype = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                       requested_name.string(), base.origin().mimetype(), *bytes);
    // Which build, settings and options produce this document, so anything
    // stored against its items can tell a re-parse that would renumber them.
    // Stamped on the base every path builds on (the VLM pipeline and the
    // collector merge alike), so no path can return a document without it.
    *base.mutable_parse() = parse_identity(request.options());

    const auto detected =
        detect_input_format(base.origin().mimetype(), requested_name, *bytes);
    if (detected.has_value() && input_format_unparsed(*detected)) {
      return unparsed_input_rejected("sources[0]", *detected, surface);
    }
    if (!request.options().from_formats().empty()) {
      if (!detected.has_value()) {
        return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            surface + ": from_formats is set but the input type '" +
                base.origin().mimetype() + "' does not map to a known InputFormat");
      }
      if (!from_formats_allows(request.options().from_formats(), *detected)) {
        return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            surface + ": from_formats does not allow " +
                pipestream::parse::v1::InputFormat_Name(*detected));
      }
    }

    const ParseInputs inputs =
        parse_inputs(call, request, scheduler, collectors, bytes, requested_name,
                     base.origin().mimetype(), std::move(*chart_extraction),
                     std::move(*picture_description), passwords);

    const auto cv_offsets = std::make_shared<
        google::protobuf::RepeatedPtrField<pipestream::parse::v1::TextOffset>>();
    const auto cv_confidence =
        std::make_shared<std::optional<pipestream::parse::v1::ConfidenceScores>>();
    const bool pdf = is_pdf(*bytes, requested_name);
    const auto& form_options = request.options();
    const bool form_fields_requested =
        form_options.has_extract_form_fields() && form_options.extract_form_fields();
    const bool form_fields_off =
        form_options.has_extract_form_fields() && !form_options.extract_form_fields();
    if (pdf && form_fields_requested && !pdf_form_widget_backend_configured()) {
      return option_rejected("extract_form_fields",
                             pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                             "true",
                             surface + ": extract_form_fields needs a PDF backend that reads "
                                       "AcroForm widgets (GRPARSE_PDF_BACKEND names none)");
    }
    // How the widgets get their keys: from the widget itself, or from the
    // text printed around it when the request asks for the geometric keying.
    const PdfFormKeying form_keying = requested_form_keying(form_options);
    // The widgets join the VLM body only on request, any other body unless
    // the request turns them off.
    const bool widgets_folded = inputs.vlm_pipeline ? form_fields_requested : !form_fields_off;
    // A request that names a keying when no widget is keyed for it is told.
    const std::optional<Warning> keying_unused =
        form_field_keying_unused(form_options, pdf, widgets_folded);
    if (pdf && widgets_folded && form_keying == PdfFormKeying::kGeometric &&
        !pdf_form_widget_backend_configured()) {
      return form_field_keying_needs_backend(form_options, surface);
    }
    if (inputs.vlm_pipeline) {
      // A request that names the LightOnOCR model goes to grpc-lighton-ocr
      // when GRPARSE_LIGHTON_TARGET is set, and to grpc-vlm-convert's
      // LightOnOCR preset otherwise; every other selection goes to
      // grpc-vlm-convert. Once grpc-lighton-ocr is chosen its failure is the
      // parse's: there is no second try on the other peer.
      VlmConvertOptions vlm = collectors == nullptr ? VlmConvertOptions{} : collectors->vlm();
      apply_vlm_convert_options(request.options(), &vlm);
      const VlmBodyEngine engine = choose_vlm_body_engine(
          vlm, collectors != nullptr && collectors->has_lighton());
      if (engine == VlmBodyEngine::kVlmConvert &&
          (collectors == nullptr || !collectors->has_vlm())) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            surface + ": pipeline VLM needs grpc-vlm-convert "
                                      "(GRPARSE_VLM_CONVERT_TARGET)");
      }
      if (inputs.tuning.render_dpi > 0.0 && vlm.render_dpi <= 0.0) {
        vlm.render_dpi = inputs.tuning.render_dpi;
      }
      if (inputs.tuning.page_range.has_value() && !vlm.page_range.has_value()) {
        vlm.page_range = inputs.tuning.page_range;
      }
      CoordinatorResult result;
      result.document = std::move(base);
      parsed->collectors_ran = true;
      const auto request_cancelled = [&call] { return call.cancelled(); };
      const VlmConvertReport report =
          engine == VlmBodyEngine::kLightonOcr
              ? convert_lighton_pages(collectors->lighton_channel(), collectors->lighton(), vlm,
                                      bytes, pdf, &result.document, inputs.inbound_deadline,
                                      request_cancelled)
              : convert_vlm_pages(collectors->vlm_channel(), vlm, bytes, pdf, &result.document,
                                  inputs.inbound_deadline, request_cancelled);
      // grpc-lighton-ocr has no Collector value of its own: its warnings
      // name it directly, the way its items' CollectorSource does.
      if (report.engine == VlmBodyEngine::kLightonOcr) {
        for (const Warning& warning : report.warnings) {
          stamp_warning(warning, kLightonCollectorName, result.document.add_warnings());
        }
      } else {
        for (const Warning& warning : report.warnings) {
          result.warnings.emplace_back(pipestream::parse::v1::COLLECTOR_VLM, warning);
        }
      }
      if (!report.success) {
        return grpc::Status(report.code, report.error.empty()
                                             ? surface + ": pipeline VLM failed"
                                             : report.error);
      }
      result.succeeded = 1;
      if (call.cancelled()) {
        return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
      }
      if (repair.has_value()) run_repair_pass(&result.document, *repair);
      if (grpc::Status enriched = derender_charts_if_configured(
              collectors, call, inputs.inbound_deadline, inputs, &result);
          !enriched.ok()) {
        return enriched;
      }
      // The VLM body gets AcroForm widgets only when the request asks:
      // unset keeps this path's output as it was.
      if (pdf && form_fields_requested && !call.cancelled()) {
        add_form_widget_warnings(
            fold_pdf_form_widgets_from_backend(*bytes, inputs.inbound_deadline, &result.document,
                                               {}, form_keying),
            &result);
      }
      if (!pdf && form_fields_requested) {
        result.warnings.emplace_back(
            pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
            Warning(pipestream::document::v1::WARNING_CODE_OPTION_NOT_APPLICABLE,
                    "extract_form_fields: the input is not a PDF, so it has no AcroForm "
                    "widgets to read"));
        record_collector_warnings(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, 1);
      }
      if (keying_unused.has_value()) add_form_widget_warnings({*keying_unused}, &result);
      const grpc::Status structure_status = check_structure(
          result.document, structure, surface, &parsed->structure_findings);
      if (!structure_status.ok()) return structure_status;
      // The offset table, as on the collector path below: derived from the
      // final document, so the response's rows and the chunker's spans name
      // the items this document carries. The CV collector did not run, so
      // there are no per-item read sources to lay over it.
      parsed->offsets = chunking::derive_offsets(result.document);
      stamp_collector_warnings(&result);
      parsed->filename = requested_name;
      parsed->result = std::move(result);
      return grpc::Status::OK;
    }
    const CvCollector run_cv(call, scheduler, bytes, pdf, cv_offsets, cv_confidence,
                             inputs.heading, inputs.inbound_deadline);

    const RoutedPlan routed = route_plan(request.options().collectors(), pdf, inputs);
    // NATIVE is model-free by definition. A plan that would put the bytes
    // through the CV models (a PDF with no inspector to read its text layer,
    // a raster image) cannot honour it, and the caller must know rather
    // than get a modelled document under a model-free label.
    if (inputs.native_pipeline &&
        std::ranges::find(routed.ids, pipestream::parse::v1::COLLECTOR_GRPARSE_CV) !=
            routed.ids.end()) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                          surface + ": pipeline NATIVE needs the pdf collector "
                                    "(GRPARSE_PDF_TARGET) for PDF input and does not "
                                    "apply to raster input");
    }
    // do_table_structure and do_picture_classification name passes of the
    // CV path. Set to true on a document that path may read (planned
    // outright, or behind the pdf routing leg), they are a request this
    // deployment cannot honour when the pass is off, and the caller hears
    // that instead of an OK document without it. NATIVE never reaches the
    // models, so there is nothing to refuse there.
    const bool cv_may_read =
        !inputs.native_pipeline &&
        (routed.pdf_routing ||
         std::ranges::find(routed.ids, pipestream::parse::v1::COLLECTOR_GRPARSE_CV) !=
             routed.ids.end());
    if (cv_may_read) {
      if (grpc::Status refused =
              refuse_disabled_passes(request.options(), scheduler.model_passes(), surface);
          !refused.ok()) {
        return refused;
      }
    }
    parsed->collectors_ran = true;
    CoordinatorResult result = run_collectors(
        build_plan(routed.ids, routed.pdf_routing, routed.office_fanout, inputs, run_cv),
        std::move(base));
    if (call.cancelled()) {
      return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
    }
    if (result.succeeded == 0) return all_failed_status(result);

    // The merged Document is complete here, and this is the one place every
    // unary surface renders from, so the post-merge repair pass runs here:
    // running headers and footers demoted to furniture, line-break
    // hyphenation rejoined, paragraphs a page break split merged.
    const bool repaired_text =
        repair.has_value() &&
        run_repair_pass(&result.document, *repair).changed_text_or_arenas();
    if (grpc::Status enriched = derender_charts_if_configured(
            collectors, call, inputs.inbound_deadline, inputs, &result);
        !enriched.ok()) {
      return enriched;
    }
    // AcroForm widgets join the finished body as field items, whichever
    // path produced it; the backend that owns the PDF layer supplies them
    // (pdf_form_widgets.h). The offset table below is derived after this
    // step, so it describes the items the fold leaves: the geometric keying
    // takes the text that became a key out of the body.
    if (!pdf && form_fields_requested) {
      result.warnings.emplace_back(
          pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
          Warning(pipestream::document::v1::WARNING_CODE_OPTION_NOT_APPLICABLE,
                  "extract_form_fields: the input is not a PDF, so it has no AcroForm "
                  "widgets to read"));
      record_collector_warnings(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, 1);
    }
    if (keying_unused.has_value()) add_form_widget_warnings({*keying_unused}, &result);
    if (pdf && !form_fields_off && !call.cancelled()) {
      add_form_widget_warnings(
          fold_pdf_form_widgets_from_backend(*bytes, inputs.inbound_deadline, &result.document,
                                             run_cv.computed_sha256(), form_keying),
          &result);
    }
    // Catalog families the CV path cannot read itself: outline, links,
    // attachments, DocumentMeta, page media sizes. When pdf-inspector
    // already supplied the catalog (fast path or CV lend), that read is
    // the file's account and the backend is not asked again. The backend
    // is the source when no inspector ran, or when the inspector failed
    // and the CV path took over.
    const bool inspector_supplied =
        inputs.inspector_supplied_catalog && inputs.inspector_supplied_catalog->load();
    if (pdf && !call.cancelled() && !inspector_supplied) {
      for (Warning& warning : apply_pdf_catalog_from_backend(
               *bytes, inputs.inbound_deadline, &result.document, run_cv.computed_sha256())) {
        result.warnings.emplace_back(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                                     std::move(warning));
      }
    }
    // The document is final here: every surface renders, chunks or delivers
    // exactly this, so the structural rules check this.
    const grpc::Status structure_status =
        check_structure(result.document, structure, surface, &parsed->structure_findings);
    if (!structure_status.ok()) return structure_status;
    // The offset table comes from the final document, so every path has
    // one and it always names the items the response carries. The CV
    // collector's own rows add how each item was read (digital or OCR), but
    // only when that collector is the entire document and the repair pass
    // left its text and arena alone: a merge renumbers arena references and
    // a repair moves text, and a label on the wrong item is worse than none.
    parsed->offsets = chunking::derive_offsets(result.document);
    if (result.succeeded == 1 && !cv_offsets->empty() && !repaired_text) {
      chunking::overlay_sources(*cv_offsets, &parsed->offsets);
    }
    stamp_collector_warnings(&result);
    parsed->filename = requested_name;
    parsed->result = std::move(result);
    parsed->confidence = std::move(*cv_confidence);
    return grpc::Status::OK;
  } catch (...) {
    return status_from_exception(std::current_exception());
  }
}

}  // namespace grparse
