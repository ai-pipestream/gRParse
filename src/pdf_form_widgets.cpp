#include "grparse/pdf_form_widgets.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <numeric>
#include <string_view>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "collectors/collector_support.h"
#include "grparse/consensus_page_source.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_backend_trailer.h"
#include "grparse/pdf_form_geometric.h"
#include "grparse/remote_page_source.h"
#include "pdf_form_items.h"
#include "pdf_form_page_content.h"
#include "targets/sha256.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

using pdf_form::add_field_item;
using pdf_form::add_field_region;
using pdf_form::add_prov;
using pdf_form::add_value_child;
using pdf_form::grow;
using pdf_form::page_box;
using pdf_form::PageSpace;
using pdf_form::set_widget_state;
using pdf_form::start_text;

// One family over every page: no rasters, no text, so the budget is the
// page walk alone.
constexpr auto kWidgetDeadline = std::chrono::seconds(120);

// One widget's FieldItem with its key and value children.
void add_field(const pdfv1::FormField& field, int page, const docv1::BoundingBox& box,
               const std::string& region_ref, const std::string& engine,
               docv1::Document* document) {
  const std::string field_ref = add_field_item(page, box, region_ref, engine, document);
  // The typed widget state; extensions the canonical JSON leaves out.
  set_widget_state(field, document->mutable_field_items(document->field_items_size() - 1));

  // The key reads like the label a person sees: the tooltip, else the name.
  const std::string key =
      field.has_alternate_name() && !field.alternate_name().empty() ? field.alternate_name()
                                                                    : field.name();
  if (!key.empty()) {
    const std::string key_ref = "#/texts/" + std::to_string(document->texts_size());
    // The key is placed with its widget like the value: a push button has
    // no value item, so its key is the only text the field puts on the
    // page, and a body item without a page is one no reader can find.
    auto* key_base = start_text(document->add_texts()->mutable_text()->mutable_base(), key_ref,
                                field_ref, docv1::DOC_ITEM_LABEL_FIELD_KEY, key, engine);
    add_prov(page, box, static_cast<int32_t>(utf8_codepoint_count(key)),
             key_base->mutable_prov());
    document->mutable_field_items(document->field_items_size() - 1)
        ->add_children()
        ->set_ref(key_ref);
  }

  const std::string value_ref = add_value_child(field, page, box, field_ref, engine, document);
  if (!value_ref.empty()) {
    document->mutable_field_items(document->field_items_size() - 1)
        ->add_children()
        ->set_ref(value_ref);
  }
}

}  // namespace

void fold_pdf_form_widgets(const std::vector<PdfPageWidgets>& pages, const std::string& engine,
                           docv1::Document* document) {
  if (document == nullptr) return;
  std::vector<const PdfPageWidgets*> ordered;
  for (const auto& page : pages) {
    if (page.page_number > 0 && !page.fields.empty()) ordered.push_back(&page);
  }
  if (ordered.empty()) return;
  std::stable_sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
    return a->page_number < b->page_number;
  });

  // Where each page's region enters the body, from the body as it stands:
  // after the last child whose running page is this page or an earlier one.
  // The positions never decrease with the page, so regions keep page order.
  const std::vector<int> running = pdf_form::running_pages(*document);
  std::vector<std::pair<size_t, std::string>> inserts;

  for (const PdfPageWidgets* page : ordered) {
    const PageSpace space =
        pdf_form::page_space(*document, page->page_number, page->page_info);
    // Reading order on the page: top edge first, then left edge; ties keep
    // the backend's /Annots order.
    std::vector<size_t> order(page->fields.size());
    std::iota(order.begin(), order.end(), size_t{0});
    // Measured on the rendered page, so a turned page reads as shown.
    std::vector<std::array<double, 4>> placed;
    placed.reserve(page->fields.size());
    for (const auto& field : page->fields) placed.push_back(space.frame.place(field.rect()));
    std::stable_sort(order.begin(), order.end(), [&placed](size_t a, size_t b) {
      if (placed[a][1] != placed[b][1]) return placed[a][1] < placed[b][1];
      return placed[a][0] < placed[b][0];
    });

    const std::string region_ref = add_field_region("#/body", engine, document);

    docv1::BoundingBox extent;
    bool any = false;
    for (const size_t index : order) {
      const docv1::BoundingBox box = page_box(page->fields[index].rect(), space);
      grow(&extent, box, &any);
      const std::string field_ref =
          "#/field_items/" + std::to_string(document->field_items_size());
      add_field(page->fields[index], page->page_number, box, region_ref, engine, document);
      // add_field may grow the field arena; re-fetch the region.
      document->mutable_field_regions(document->field_regions_size() - 1)
          ->add_children()
          ->set_ref(field_ref);
    }
    add_prov(page->page_number, extent, 0,
             document->mutable_field_regions(document->field_regions_size() - 1)->mutable_prov());

    size_t position = 0;
    for (size_t index = 0; index < running.size(); ++index) {
      if (running[index] <= page->page_number) position = index + 1;
    }
    inserts.emplace_back(position, region_ref);
  }

  // Rebuild the body's child list with the regions spliced in.
  google::protobuf::RepeatedPtrField<docv1::RefItem> children;
  const auto& existing = document->body().children();
  size_t next = 0;
  for (int index = 0; index <= existing.size(); ++index) {
    while (next < inserts.size() && inserts[next].first == static_cast<size_t>(index)) {
      children.Add()->set_ref(inserts[next].second);
      ++next;
    }
    if (index < existing.size()) *children.Add() = existing.Get(index);
  }
  *document->mutable_body()->mutable_children() = std::move(children);
}

namespace {

PdfWidgetFetch fetch_pdf_form_widgets_with_sha256(
    const std::string& bytes, const std::string& target,
    std::chrono::system_clock::time_point deadline, bool handshake,
    const std::string& sha256, const CollectorCancelled& cancelled = {}) {
  PdfWidgetFetch fetch;
  try {
    auto stub = pdfv1::PdfBackendService::NewStub(pdf_backend_channel(target));
    const auto budget = std::chrono::system_clock::now() + kWidgetDeadline;
    bool sent_bytes = !handshake;
    for (;;) {
      grpc::ClientContext context;
      // The inbound call's cancel ends this call with it.
      CancelWatch watch(context, cancelled);
      context.set_deadline(std::min(deadline, budget));
      pdfv1::ParseRequest request;
      if (handshake) request.mutable_document()->set_sha256(sha256);
      if (sent_bytes) request.mutable_document()->set_data(bytes);
      request.add_families(pdfv1::PDF_FAMILY_FORM_FIELDS);
      auto reader = stub->Parse(&context, request);

      pdfv1::ParseResponse message;
      std::map<uint32_t, pdfv1::PageInfo> infos;
      std::map<uint32_t, std::vector<pdfv1::FormField>> fields;
      std::optional<pdfv1::LoadStatus> load_status;
      std::string load_detail;
      bool skipped = false;
      // The answer against its own trailer, so a form the engine read part
      // of, or that lost fields on the way, is not handed on as the form.
      PdfParseTally tally;
      while (reader->Read(&message)) {
        tally.absorb(message);
        if (message.has_header()) {
          const auto& caps = message.header().capabilities();
          load_status = caps.load_status();
          load_detail = caps.load_detail();
          fetch.engine = caps.backend_name();
          for (const auto& info : message.header().pages()) {
            infos[info.page_index()] = info;
          }
          if (caps.load_status() != pdfv1::LOAD_STATUS_OK) continue;
          // The contract reads a family missing from the verdicts as
          // unsupported. Absent or unsupported, there is nothing to wait
          // for, and the page walk is cancelled rather than drained.
          auto support = pdfv1::FAMILY_SUPPORT_UNSUPPORTED_BY_BACKEND;
          for (const auto& verdict : caps.families()) {
            if (verdict.family() == pdfv1::PDF_FAMILY_FORM_FIELDS) support = verdict.support();
          }
          if (support != pdfv1::FAMILY_SUPPORT_SUPPORTED) {
            fetch.ok = true;
            fetch.unsupported = support != pdfv1::FAMILY_SUPPORT_ABSENT_IN_DOCUMENT;
            skipped = true;
            context.TryCancel();
            break;
          }
        } else if (message.has_page()) {
          for (const auto& field : message.page().form_fields()) {
            fields[message.page().page_index()].push_back(field);
          }
        }
      }
      const grpc::Status status = reader->Finish();
      if (skipped) return fetch;
      if (!status.ok()) {
        fetch.error = target + ": " + status.error_message();
        if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
          fetch.timed_out = true;
          fetch.error += " (" +
                         time_limit_name(deadline, std::min(deadline, budget),
                                         "the " + std::to_string(kWidgetDeadline.count()) +
                                             " s form field limit") +
                         " ran out)";
        }
        return fetch;
      }
      if (load_status == pdfv1::LOAD_STATUS_BYTES_REQUIRED && !sent_bytes) {
        sent_bytes = true;
        continue;
      }
      if (load_status != pdfv1::LOAD_STATUS_OK) {
        fetch.error = target + ": " +
                      pdfv1::LoadStatus_Name(load_status.value_or(pdfv1::LOAD_STATUS_UNSPECIFIED)) +
                      (load_detail.empty() ? "" : " (" + load_detail + ")");
        return fetch;
      }
      for (auto& [index, list] : fields) {
        PdfPageWidgets page;
        page.page_number = static_cast<int>(index) + 1;
        if (const auto info = infos.find(index); info != infos.end()) {
          page.page_info = info->second;
        }
        page.fields = std::move(list);
        fetch.pages.push_back(std::move(page));
      }
      // The call covers every page, so a total that does not match names no
      // page; what the engine skipped names the page the engine named.
      fetch.warnings = tally.warnings(fetch.engine.empty() ? target : fetch.engine, std::nullopt);
      fetch.ok = true;
      return fetch;
    }
  } catch (const std::exception& error) {
    fetch.ok = false;
    fetch.error = target + ": " + error.what();
    return fetch;
  }
}

}  // namespace

PdfWidgetFetch fetch_pdf_form_widgets(const std::string& bytes, const std::string& target,
                                      std::chrono::system_clock::time_point deadline) {
  const char* handshake_env = std::getenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
  const bool handshake =
      handshake_env == nullptr || std::string_view(handshake_env) != "off";
  const std::string sha256 = handshake ? targets::sha256_hex(bytes) : std::string();
  return fetch_pdf_form_widgets_with_sha256(bytes, target, deadline, handshake, sha256);
}

bool pdf_form_widget_backend_configured() {
  try {
    const std::optional<std::string> configured = remote_pdf_backend_target();
    return configured.has_value() && !split_backend_targets(*configured).empty();
  } catch (const std::exception&) {
    return true;
  }
}

PdfFormWidgetAnswer fetch_pdf_form_widgets_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    const std::string& precomputed_sha256, CollectorCancelled cancelled, PdfFormKeying keying) {
  PdfFormWidgetAnswer answer;
  try {
    std::optional<std::string> configured;
    try {
      configured = remote_pdf_backend_target();
    } catch (const std::exception& error) {
      answer.warnings.emplace_back(docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE,
                                   std::string("AcroForm widgets not read: ") + error.what());
      return answer;
    }
    if (!configured.has_value()) return answer;
    const std::vector<std::string> targets = split_backend_targets(*configured);
    if (targets.empty()) return answer;
    const char* handshake_env = std::getenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
    const bool handshake =
        handshake_env == nullptr || std::string_view(handshake_env) != "off";
    const std::string sha256 =
        handshake ? (precomputed_sha256.empty() ? targets::sha256_hex(bytes) : precomputed_sha256)
                  : std::string();
    std::vector<std::string> failures;
    bool timed_out = false;
    // The backends that answered and do not read the family, as "target
    // (engine)".
    std::vector<std::string> without_family;
    for (const std::string& target : targets) {
      if (cancelled && cancelled()) {
        failures.push_back(target + ": not asked, the request was cancelled");
        continue;
      }
      PdfWidgetFetch fetch = fetch_pdf_form_widgets_with_sha256(bytes, target, deadline,
                                                                handshake, sha256, cancelled);
      if (!fetch.ok) {
        timed_out = timed_out || fetch.timed_out;
        failures.push_back(std::move(fetch.error));
        continue;
      }
      // A backend without the family is no answer; the next one may have it.
      if (fetch.unsupported) {
        without_family.push_back(fetch.engine.empty() ? target
                                                      : target + " (" + fetch.engine + ")");
        continue;
      }
      answer.answered = true;
      answer.engine = std::move(fetch.engine);
      answer.pages = std::move(fetch.pages);
      answer.warnings = std::move(fetch.warnings);
      if (keying == PdfFormKeying::kGeometric) {
        // What is printed around the widgets, from the backend that sent
        // them: the same engine's frame for both.
        fetch_pdf_form_page_content(bytes, target, deadline, sha256, cancelled, answer.engine,
                                    &answer.pages, &answer.warnings);
      }
      return answer;
    }
    // Nobody answered for the family, so whether the PDF has a form is not
    // known, and the caller must not take the document for one without. A
    // backend that failed might have read it: that is a failed read, whatever
    // the others lack. Only when every backend answered and none reads the
    // family is it the deployment that cannot.
    if (!failures.empty()) {
      std::string message = "AcroForm widgets not read:";
      for (const std::string& failure : failures) message += " " + failure + ";";
      message.pop_back();
      Warning unread(docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE, std::move(message));
      if (timed_out) unread = std::move(unread).out_of_time();
      answer.warnings.push_back(std::move(unread));
      return answer;
    }
    std::string message =
        "AcroForm widgets not read: no configured PDF backend reads form fields:";
    for (const std::string& backend : without_family) message += " " + backend + ",";
    message.pop_back();
    answer.warnings.emplace_back(docv1::WARNING_CODE_FORM_FIELDS_UNSUPPORTED,
                                 std::move(message));
    return answer;
  } catch (const std::exception& error) {
    // Hashing the bytes or building a message ran out of memory: still a
    // form nobody read, and said as one.
    PdfFormWidgetAnswer unread;
    unread.warnings.emplace_back(docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE,
                                 std::string("AcroForm widgets not read: ") + error.what());
    return unread;
  }
}

std::vector<Warning> fold_pdf_form_widgets_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    docv1::Document* document, const std::string& precomputed_sha256, PdfFormKeying keying) {
  if (document == nullptr) return {};
  PdfFormWidgetAnswer answer =
      fetch_pdf_form_widgets_from_backend(bytes, deadline, precomputed_sha256, {}, keying);
  if (!answer.answered) return std::move(answer.warnings);
  if (keying == PdfFormKeying::kGeometric) {
    for (Warning& warning :
         fold_pdf_form_widgets_geometric(answer.pages, answer.engine, document)) {
      answer.warnings.push_back(std::move(warning));
    }
  } else {
    fold_pdf_form_widgets(answer.pages, answer.engine, document);
  }
  return std::move(answer.warnings);
}

}  // namespace grparse
