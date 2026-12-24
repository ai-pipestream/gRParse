#include "grparse/pdf_catalog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <ranges>
#include <string_view>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "collectors/collector_support.h"
#include "grparse/consensus_page_source.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_page_frame.h"
#include "grparse/remote_page_source.h"
#include "targets/sha256.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace parsev1 = ai::pipestream::parse::v1;

constexpr auto kCatalogDeadline = std::chrono::seconds(120);
constexpr std::string_view kAttachmentScheme = "pdf-embedded-file:";

std::string page_ref(int page_no) { return "#/pages/" + std::to_string(page_no); }

std::string trim(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

void split_keywords(const std::string& raw, docv1::DocumentMeta* meta) {
  std::string current;
  for (const char ch : raw) {
    if (ch == ',' || ch == ';') {
      const std::string word = trim(current);
      if (!word.empty()) meta->add_keywords(word);
      current.clear();
    } else {
      current.push_back(ch);
    }
  }
  const std::string word = trim(current);
  if (!word.empty()) meta->add_keywords(word);
}

std::optional<docv1::Trapped> parse_trapped(const std::string& raw) {
  std::string lower = raw;
  for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (lower == "true") return docv1::TRAPPED_TRUE;
  if (lower == "false") return docv1::TRAPPED_FALSE;
  if (lower == "unknown") return docv1::TRAPPED_UNKNOWN;
  return std::nullopt;
}

void fill_meta_field_strings(const docv1::DocumentMeta& from, docv1::DocumentMeta* to) {
  if (from.has_title() && !to->has_title()) to->set_title(from.title());
  if (to->authors().empty()) {
    for (const auto& author : from.authors()) to->add_authors(author);
  }
  if (from.has_created() && !to->has_created()) *to->mutable_created() = from.created();
  if (from.has_modified() && !to->has_modified()) *to->mutable_modified() = from.modified();
  if (from.has_language() && !to->has_language()) to->set_language(from.language());
  if (from.has_generator() && !to->has_generator()) to->set_generator(from.generator());
  if (to->keywords().empty()) {
    for (const auto& keyword : from.keywords()) to->add_keywords(keyword);
  }
  if (from.has_created_raw() && !to->has_created_raw()) to->set_created_raw(from.created_raw());
  if (from.has_modified_raw() && !to->has_modified_raw()) {
    to->set_modified_raw(from.modified_raw());
  }
  if (from.has_subject() && !to->has_subject()) to->set_subject(from.subject());
  if (from.has_format_version() && !to->has_format_version()) {
    to->set_format_version(from.format_version());
  }
  if (from.has_structured() && !to->has_structured()) to->set_structured(from.structured());
  if (from.has_authoring_tool() && !to->has_authoring_tool()) {
    to->set_authoring_tool(from.authoring_tool());
  }
  if (from.has_protection() && !to->has_protection()) *to->mutable_protection() = from.protection();
  if (from.has_raw_metadata() && !to->has_raw_metadata()) {
    to->set_raw_metadata(from.raw_metadata());
  }
  if (from.has_trapped() && !to->has_trapped()) to->set_trapped(from.trapped());
}

bool centre_inside(const docv1::BoundingBox& run, const docv1::BoundingBox& link) {
  const double cx = (run.l() + run.r()) / 2.0;
  const double cy = (run.t() + run.b()) / 2.0;
  const double left = std::min(link.l(), link.r());
  const double right = std::max(link.l(), link.r());
  const double top = std::min(link.t(), link.b());
  const double bottom = std::max(link.t(), link.b());
  return cx >= left && cx <= right && cy >= top && cy <= bottom;
}

docv1::BoundingBox scale_box(const docv1::BoundingBox& box, double sx, double sy) {
  docv1::BoundingBox out = box;
  out.set_l(box.l() * sx);
  out.set_r(box.r() * sx);
  out.set_t(box.t() * sy);
  out.set_b(box.b() * sy);
  return out;
}

void page_scale(const docv1::Document& document, const PdfCatalog& catalog, int page_no,
                double* sx, double* sy) {
  *sx = 1.0;
  *sy = 1.0;
  const auto page = document.pages().find(page_no);
  const auto cat = catalog.pages.find(page_no);
  if (page == document.pages().end() || cat == catalog.pages.end()) return;
  if (!page->second.has_size() || !cat->second.size.has_value()) return;
  if (cat->second.size->width() > 0) {
    *sx = page->second.size().width() / cat->second.size->width();
  }
  if (cat->second.size->height() > 0) {
    *sy = page->second.size().height() / cat->second.size->height();
  }
}

void page_scale_page_data(const parsev1::PageData& page, const PdfCatalog& catalog, double* sx,
                          double* sy) {
  *sx = 1.0;
  *sy = 1.0;
  const auto cat = catalog.pages.find(page.page_number());
  if (cat == catalog.pages.end() || !page.page_meta().has_size() ||
      !cat->second.size.has_value()) {
    return;
  }
  if (cat->second.size->width() > 0) {
    *sx = page.page_meta().size().width() / cat->second.size->width();
  }
  if (cat->second.size->height() > 0) {
    *sy = page.page_meta().size().height() / cat->second.size->height();
  }
}

bool span_already(const docv1::TextItemBase& base, int start, int end,
                  const PdfHyperlinkRegion& link) {
  for (const auto& span : base.spans()) {
    if (!span.has_range() || span.range().start() != start || span.range().end() != end) {
      continue;
    }
    if (!link.uri.empty() && span.hyperlink() == link.uri) return true;
    if (link.dest_page_no > 0 && span.has_target() &&
        span.target().ref() == page_ref(link.dest_page_no)) {
      return true;
    }
  }
  return false;
}

void add_link_span(docv1::TextItemBase* base, int start, int end, const PdfHyperlinkRegion& link) {
  if (start >= end) return;
  if (span_already(*base, start, end, link)) return;
  auto* span = base->add_spans();
  span->mutable_range()->set_start(start);
  span->mutable_range()->set_end(end);
  if (!link.uri.empty()) {
    span->set_hyperlink(link.uri);
  } else if (link.dest_page_no > 0) {
    span->mutable_target()->set_ref(page_ref(link.dest_page_no));
  }
}

void join_text(docv1::TextItemBase* base, const std::vector<PdfHyperlinkRegion>& links, double sx,
               double sy) {
  if (base == nullptr) return;
  const int whole = static_cast<int>(utf8_codepoint_count(base->text()));
  for (const auto& prov : base->prov()) {
    if (!prov.has_bbox()) continue;
    for (const auto& link : links) {
      if (link.page_no != prov.page_no()) continue;
      if (!centre_inside(prov.bbox(), scale_box(link.bbox, sx, sy))) continue;
      const int start = prov.has_charspan() ? prov.charspan().start() : 0;
      const int end = prov.has_charspan() ? prov.charspan().end() : whole;
      add_link_span(base, start, end, link);
    }
  }
}

void join_picture(docv1::PictureItem* picture, const std::vector<PdfHyperlinkRegion>& links,
                  double sx, double sy) {
  if (picture == nullptr || picture->prov().empty() || !picture->prov(0).has_bbox()) return;
  if (picture->has_hyperlink() || picture->has_target()) return;
  const auto& prov = picture->prov(0);
  for (const auto& link : links) {
    if (link.page_no != prov.page_no()) continue;
    if (!centre_inside(prov.bbox(), scale_box(link.bbox, sx, sy))) continue;
    if (!link.uri.empty()) {
      picture->set_hyperlink(link.uri);
    } else if (link.dest_page_no > 0) {
      picture->mutable_target()->set_ref(page_ref(link.dest_page_no));
    }
    return;
  }
}

void apply_page_fields(const PdfPageCatalog& from, docv1::PageItem* to) {
  if (from.page_label.has_value() && !to->has_page_label()) to->set_page_label(*from.page_label);
  if (from.media_size.has_value() && !to->has_media_size()) *to->mutable_media_size() = *from.media_size;
  if (from.user_unit.has_value() && !to->has_user_unit()) to->set_user_unit(*from.user_unit);
}

void collect_inspector_links(const docv1::Document& inspector, PdfCatalog* catalog) {
  for (const auto& item : inspector.texts()) {
    const auto* base = text_base_of(item);
    if (base == nullptr) continue;
    std::string uri = base->has_hyperlink() ? base->hyperlink() : std::string();
    int dest = 0;
    for (const auto& span : base->spans()) {
      if (uri.empty() && span.has_hyperlink()) uri = span.hyperlink();
      if (dest == 0 && span.has_target()) {
        const std::string& ref = span.target().ref();
        constexpr std::string_view prefix = "#/pages/";
        if (ref.starts_with(prefix)) dest = std::atoi(ref.c_str() + prefix.size());
      }
    }
    if (uri.empty() && dest == 0) continue;
    for (const auto& prov : base->prov()) {
      if (!prov.has_bbox()) continue;
      PdfHyperlinkRegion region;
      region.page_no = prov.page_no();
      region.bbox = prov.bbox();
      region.uri = uri;
      region.dest_page_no = dest;
      catalog->hyperlinks.push_back(std::move(region));
    }
  }
  for (const auto& picture : inspector.pictures()) {
    if (!picture.has_hyperlink() && !picture.has_target()) continue;
    int dest = 0;
    if (picture.has_target()) {
      const std::string& ref = picture.target().ref();
      constexpr std::string_view prefix = "#/pages/";
      if (ref.starts_with(prefix)) dest = std::atoi(ref.c_str() + prefix.size());
    }
    for (const auto& prov : picture.prov()) {
      if (!prov.has_bbox()) continue;
      PdfHyperlinkRegion region;
      region.page_no = prov.page_no();
      region.bbox = prov.bbox();
      if (picture.has_hyperlink()) region.uri = picture.hyperlink();
      region.dest_page_no = dest;
      catalog->hyperlinks.push_back(std::move(region));
    }
  }
}

void flatten_outline(const google::protobuf::RepeatedPtrField<pdfv1::OutlineNode>& nodes,
                     int level, std::vector<docv1::OutlineEntry>* out) {
  for (const auto& node : nodes) {
    docv1::OutlineEntry entry;
    entry.set_title(node.title());
    entry.set_level(level);
    if (node.has_destination()) {
      const int page_no = static_cast<int>(node.destination().page_index()) + 1;
      entry.set_page_no(page_no);
      entry.mutable_target()->set_ref(page_ref(page_no));
    }
    out->push_back(std::move(entry));
    flatten_outline(node.children(), level + 1, out);
  }
}

docv1::Size rotated_box_size(const pdfv1::BoundingBox& box, int rotation) {
  docv1::Size size;
  const double width = std::abs(box.x1() - box.x0());
  const double height = std::abs(box.y1() - box.y0());
  if (rotation % 180 != 0) {
    size.set_width(height);
    size.set_height(width);
  } else {
    size.set_width(width);
    size.set_height(height);
  }
  return size;
}

bool boxes_differ(const pdfv1::BoundingBox& a, const pdfv1::BoundingBox& b) {
  return std::abs(a.x0() - b.x0()) > 1e-6 || std::abs(a.y0() - b.y0()) > 1e-6 ||
         std::abs(a.x1() - b.x1()) > 1e-6 || std::abs(a.y1() - b.y1()) > 1e-6;
}

PdfCatalogFetch fetch_pdf_catalog_with_sha256(
    const std::string& bytes, const std::string& target,
    std::chrono::system_clock::time_point deadline, bool handshake, const std::string& sha256,
    const CollectorCancelled& cancelled) {
  PdfCatalogFetch fetch;
  try {
    auto stub = pdfv1::PdfBackendService::NewStub(pdf_backend_channel(target));
    const auto budget = std::chrono::system_clock::now() + kCatalogDeadline;
    bool sent_bytes = !handshake;
    for (;;) {
      grpc::ClientContext context;
      CancelWatch watch(context, cancelled);
      context.set_deadline(std::min(deadline, budget));
      pdfv1::ParseRequest request;
      if (handshake) request.mutable_document()->set_sha256(sha256);
      if (sent_bytes) request.mutable_document()->set_data(bytes);
      request.add_families(pdfv1::PDF_FAMILY_HYPERLINKS);
      request.add_families(pdfv1::PDF_FAMILY_OUTLINE);
      request.add_families(pdfv1::PDF_FAMILY_DOC_METADATA);
      request.add_families(pdfv1::PDF_FAMILY_ATTACHMENTS);
      request.add_families(pdfv1::PDF_FAMILY_ENCRYPTION_INFO);
      auto reader = stub->Parse(&context, request);

      pdfv1::ParseResponse message;
      std::map<uint32_t, pdfv1::PageInfo> infos;
      std::map<uint32_t, std::vector<pdfv1::Hyperlink>> hyperlinks;
      std::optional<pdfv1::DocMeta> doc_meta;
      std::optional<pdfv1::EncryptionInfo> encryption;
      google::protobuf::RepeatedPtrField<pdfv1::OutlineNode> outline;
      std::vector<pdfv1::AttachmentMeta> attachments;
      std::optional<pdfv1::LoadStatus> load_status;
      std::string load_detail;
      while (reader->Read(&message)) {
        if (message.has_header()) {
          const auto& caps = message.header().capabilities();
          load_status = caps.load_status();
          load_detail = caps.load_detail();
          fetch.engine = caps.backend_name();
          for (const auto& info : message.header().pages()) infos[info.page_index()] = info;
        } else if (message.has_page()) {
          for (const auto& link : message.page().hyperlinks()) {
            hyperlinks[message.page().page_index()].push_back(link);
          }
        } else if (message.has_doc_meta()) {
          doc_meta = message.doc_meta();
        } else if (message.has_encryption()) {
          encryption = message.encryption();
        } else if (message.has_outline()) {
          outline = message.outline().roots();
        } else if (message.has_attachment()) {
          attachments.push_back(message.attachment());
        }
      }
      const grpc::Status status = reader->Finish();
      if (!status.ok()) {
        fetch.error = target + ": " + status.error_message();
        if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) fetch.timed_out = true;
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
      fetch.catalog = catalog_from_backend_families(
          doc_meta ? &*doc_meta : nullptr, encryption ? &*encryption : nullptr, outline,
          attachments, infos, hyperlinks);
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

PdfCatalog catalog_from_inspector_document(const docv1::Document& inspector) {
  PdfCatalog catalog;
  if (inspector.has_source_meta()) catalog.source_meta = inspector.source_meta();
  catalog.outline.assign(inspector.outline().begin(), inspector.outline().end());
  catalog.attachments.assign(inspector.attachments().begin(), inspector.attachments().end());
  catalog.anchors.assign(inspector.anchors().begin(), inspector.anchors().end());
  for (const auto& [page_no, page] : inspector.pages()) {
    PdfPageCatalog item;
    item.page_no = page_no;
    if (page.has_page_label()) item.page_label = page.page_label();
    if (page.has_media_size()) item.media_size = page.media_size();
    if (page.has_user_unit()) item.user_unit = page.user_unit();
    if (page.has_size()) item.size = page.size();
    catalog.pages[page_no] = std::move(item);
  }
  collect_inspector_links(inspector, &catalog);
  return catalog;
}

PdfCatalog catalog_from_backend_families(
    const pdfv1::DocMeta* doc_meta, const pdfv1::EncryptionInfo* encryption,
    const google::protobuf::RepeatedPtrField<pdfv1::OutlineNode>& outline,
    const std::vector<pdfv1::AttachmentMeta>& attachments,
    const std::map<uint32_t, pdfv1::PageInfo>& pages,
    const std::map<uint32_t, std::vector<pdfv1::Hyperlink>>& hyperlinks) {
  PdfCatalog catalog;
  if (doc_meta != nullptr || encryption != nullptr) {
    docv1::DocumentMeta meta;
    if (doc_meta != nullptr) {
      if (doc_meta->has_title() && !doc_meta->title().empty()) meta.set_title(doc_meta->title());
      if (doc_meta->has_author() && !doc_meta->author().empty()) {
        meta.add_authors(doc_meta->author());
      }
      if (doc_meta->has_subject() && !doc_meta->subject().empty()) {
        meta.set_subject(doc_meta->subject());
      }
      if (doc_meta->has_keywords() && !doc_meta->keywords().empty()) {
        split_keywords(doc_meta->keywords(), &meta);
      }
      if (doc_meta->has_creator() && !doc_meta->creator().empty()) {
        meta.set_authoring_tool(doc_meta->creator());
      }
      if (doc_meta->has_producer() && !doc_meta->producer().empty()) {
        meta.set_generator(doc_meta->producer());
      }
      if (doc_meta->has_created_raw() && !doc_meta->created_raw().empty()) {
        meta.set_created_raw(doc_meta->created_raw());
      }
      if (doc_meta->has_modified_raw() && !doc_meta->modified_raw().empty()) {
        meta.set_modified_raw(doc_meta->modified_raw());
      }
      if (doc_meta->has_pdf_version() && !doc_meta->pdf_version().empty()) {
        meta.set_format_version(doc_meta->pdf_version());
      }
      meta.set_structured(doc_meta->tagged());
      if (doc_meta->has_trapped()) {
        if (const auto trapped = parse_trapped(doc_meta->trapped())) meta.set_trapped(*trapped);
      }
      if (doc_meta->has_xmp_xml() && !doc_meta->xmp_xml().empty()) {
        meta.set_raw_metadata(doc_meta->xmp_xml());
      }
    }
    if (encryption != nullptr) {
      auto* protection = meta.mutable_protection();
      protection->set_encrypted(true);
      if (encryption->has_filter() && !encryption->filter().empty()) {
        protection->set_handler(encryption->filter());
      }
      if (encryption->has_key_length_bits() && encryption->key_length_bits() > 0) {
        protection->set_key_bits(static_cast<int32_t>(encryption->key_length_bits()));
      }
      protection->set_allows_extraction(encryption->can_copy());
      protection->set_allows_printing(encryption->can_print());
    }
    catalog.source_meta = std::move(meta);
  }

  flatten_outline(outline, 1, &catalog.outline);

  for (const auto& file : attachments) {
    docv1::SubDocumentRef ref;
    ref.set_id(std::string(kAttachmentScheme) + file.name());
    ref.set_name(file.name());
    if (file.has_mime_type()) ref.set_media_type(file.mime_type());
    if (file.has_size_bytes()) ref.set_size_bytes(file.size_bytes());
    catalog.attachments.push_back(std::move(ref));
  }

  for (const auto& [index, info] : pages) {
    PdfPageCatalog page;
    page.page_no = static_cast<int>(index) + 1;
    docv1::Size display;
    display.set_width(info.width_pts());
    display.set_height(info.height_pts());
    page.size = display;
    if (info.has_media_box()) {
      const pdfv1::BoundingBox crop = info.has_crop_box() ? info.crop_box() : info.media_box();
      if (boxes_differ(info.media_box(), crop)) {
        page.media_size = rotated_box_size(info.media_box(), info.rotation_degrees());
      }
    }
    catalog.pages[page.page_no] = std::move(page);

    const auto links = hyperlinks.find(index);
    if (links == hyperlinks.end()) continue;
    const PdfPageFrame frame(info);
    for (const auto& link : links->second) {
      if (!link.has_bbox()) continue;
      const auto placed = frame.place(link.bbox());
      PdfHyperlinkRegion region;
      region.page_no = page.page_no;
      region.bbox.set_l(placed[0]);
      region.bbox.set_t(placed[1]);
      region.bbox.set_r(placed[2]);
      region.bbox.set_b(placed[3]);
      region.bbox.set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
      if (link.has_uri() && !link.uri().empty()) {
        region.uri = link.uri();
      } else if (link.has_destination()) {
        region.dest_page_no = static_cast<int>(link.destination().page_index()) + 1;
      } else {
        continue;
      }
      catalog.hyperlinks.push_back(std::move(region));
    }
  }
  return catalog;
}

void apply_pdf_catalog(const PdfCatalog& catalog, docv1::Document* document) {
  if (document == nullptr) return;
  if (catalog.source_meta.has_value()) {
    if (!document->has_source_meta()) {
      *document->mutable_source_meta() = *catalog.source_meta;
    } else {
      fill_meta_field_strings(*catalog.source_meta, document->mutable_source_meta());
    }
  }
  if (document->outline().empty()) {
    for (const auto& entry : catalog.outline) *document->add_outline() = entry;
  }
  if (document->attachments().empty()) {
    for (const auto& file : catalog.attachments) *document->add_attachments() = file;
  }
  if (document->anchors().empty()) {
    for (const auto& anchor : catalog.anchors) *document->add_anchors() = anchor;
  }
  for (const auto& [page_no, page] : catalog.pages) {
    auto it = document->mutable_pages()->find(page_no);
    if (it == document->mutable_pages()->end()) continue;
    apply_page_fields(page, &it->second);
  }
  if (catalog.hyperlinks.empty()) return;
  for (auto& item : *document->mutable_texts()) {
    auto* base = mutable_text_base_of(&item);
    if (base == nullptr || base->prov().empty()) continue;
    double sx = 1.0;
    double sy = 1.0;
    page_scale(*document, catalog, base->prov(0).page_no(), &sx, &sy);
    join_text(base, catalog.hyperlinks, sx, sy);
  }
  for (auto& picture : *document->mutable_pictures()) {
    if (picture.prov().empty()) continue;
    double sx = 1.0;
    double sy = 1.0;
    page_scale(*document, catalog, picture.prov(0).page_no(), &sx, &sy);
    join_picture(&picture, catalog.hyperlinks, sx, sy);
  }
}

void lend_pdf_catalog(const docv1::Document& from, docv1::Document* to) {
  apply_pdf_catalog(catalog_from_inspector_document(from), to);
}

void join_pdf_hyperlinks(const std::vector<PdfHyperlinkRegion>& links, docv1::Document* document) {
  if (document == nullptr || links.empty()) return;
  PdfCatalog catalog;
  catalog.hyperlinks = links;
  for (auto& item : *document->mutable_texts()) {
    auto* base = mutable_text_base_of(&item);
    if (base == nullptr || base->prov().empty()) continue;
    double sx = 1.0;
    double sy = 1.0;
    page_scale(*document, catalog, base->prov(0).page_no(), &sx, &sy);
    // Scale uses catalog page size when present; inspector links already
    // sit in inspector page space, so a missing catalog size leaves 1.
    join_text(base, links, sx, sy);
  }
  for (auto& picture : *document->mutable_pictures()) {
    if (picture.prov().empty()) continue;
    double sx = 1.0;
    double sy = 1.0;
    page_scale(*document, catalog, picture.prov(0).page_no(), &sx, &sy);
    join_picture(&picture, links, sx, sy);
  }
}

void apply_pdf_catalog_to_page(const PdfCatalog& catalog, parsev1::PageData* page) {
  if (page == nullptr) return;
  if (const auto it = catalog.pages.find(page->page_number()); it != catalog.pages.end()) {
    apply_page_fields(it->second, page->mutable_page_meta());
  }
  double sx = 1.0;
  double sy = 1.0;
  page_scale_page_data(*page, catalog, &sx, &sy);
  for (auto& item : *page->mutable_texts()) {
    join_text(mutable_text_base_of(&item), catalog.hyperlinks, sx, sy);
  }
  for (auto& picture : *page->mutable_pictures()) {
    join_picture(&picture, catalog.hyperlinks, sx, sy);
  }
}

bool describes_any_of(const PdfCatalog& catalog, const std::vector<int>& page_nos) {
  const auto among_them = [&](int page_no) {
    return std::ranges::binary_search(page_nos, page_no);
  };
  const auto says_something = [&](const PdfPageCatalog& page) {
    return (page.page_label.has_value() || page.media_size.has_value() ||
            page.user_unit.has_value()) &&
           among_them(page.page_no);
  };
  return std::ranges::any_of(catalog.pages | std::views::values, says_something) ||
         std::ranges::any_of(catalog.hyperlinks, among_them, &PdfHyperlinkRegion::page_no);
}

PdfCatalogFetch fetch_pdf_catalog(const std::string& bytes, const std::string& target,
                                  std::chrono::system_clock::time_point deadline,
                                  const std::string& precomputed_sha256,
                                  CollectorCancelled cancelled) {
  const char* handshake_env = std::getenv("GRPARSE_PDF_BACKEND_HANDSHAKE");
  const bool handshake = handshake_env == nullptr || std::string_view(handshake_env) != "off";
  const std::string sha256 =
      handshake ? (precomputed_sha256.empty() ? targets::sha256_hex(bytes) : precomputed_sha256)
                : std::string();
  return fetch_pdf_catalog_with_sha256(bytes, target, deadline, handshake, sha256, cancelled);
}

bool pdf_catalog_backend_configured() {
  try {
    const std::optional<std::string> configured = remote_pdf_backend_target();
    return configured.has_value() && !split_backend_targets(*configured).empty();
  } catch (const std::exception&) {
    return true;
  }
}

PdfCatalogAnswer fetch_pdf_catalog_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    const std::string& precomputed_sha256, CollectorCancelled cancelled) {
  PdfCatalogAnswer answer;
  try {
    std::optional<std::string> configured;
    try {
      configured = remote_pdf_backend_target();
    } catch (const std::exception& error) {
      answer.warnings.emplace_back(docv1::WARNING_CODE_UNSPECIFIED,
                                   std::string("PDF catalog not read: ") + error.what());
      return answer;
    }
    if (!configured.has_value()) return answer;
    const std::vector<std::string> targets = split_backend_targets(*configured);
    if (targets.empty()) return answer;
    std::vector<std::string> failures;
    for (const std::string& target : targets) {
      if (cancelled && cancelled()) {
        failures.push_back(target + ": not asked, the request was cancelled");
        continue;
      }
      PdfCatalogFetch fetch =
          fetch_pdf_catalog(bytes, target, deadline, precomputed_sha256, cancelled);
      if (!fetch.ok) {
        failures.push_back(std::move(fetch.error));
        continue;
      }
      answer.answered = true;
      answer.catalog = std::move(fetch.catalog);
      return answer;
    }
    if (!failures.empty()) {
      std::string message = "PDF catalog not read:";
      for (const std::string& failure : failures) message += " " + failure + ";";
      message.pop_back();
      answer.warnings.emplace_back(docv1::WARNING_CODE_UNSPECIFIED, std::move(message));
    }
    return answer;
  } catch (const std::exception& error) {
    answer.warnings.emplace_back(docv1::WARNING_CODE_UNSPECIFIED,
                                 std::string("PDF catalog not read: ") + error.what());
    return answer;
  }
}

std::vector<Warning> apply_pdf_catalog_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    docv1::Document* document, const std::string& precomputed_sha256,
    CollectorCancelled cancelled) {
  if (document == nullptr) return {};
  PdfCatalogAnswer answer =
      fetch_pdf_catalog_from_backend(bytes, deadline, precomputed_sha256, std::move(cancelled));
  if (answer.answered) apply_pdf_catalog(answer.catalog, document);
  return std::move(answer.warnings);
}

}  // namespace grparse
