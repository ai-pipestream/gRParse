#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <system_error>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

// The server sniffs PDF magic when the content type is absent, so only name
// the types this tool knows; anything else streams untyped.
std::string content_type_for(const fs::path& document) {
  std::string extension = document.extension().string();
  for (char& letter : extension) letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
  if (extension == ".pdf") return "application/pdf";
  if (extension == ".png") return "image/png";
  if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
  if (extension == ".tif" || extension == ".tiff") return "image/tiff";
  return "";
}

// Fingerprint of the page preview bytes, so two servers can be asked whether
// they rendered the same pixels before their detections are compared at all.
// FNV-1a, not a cryptographic digest - the question is only same-or-different.
uint64_t fingerprint(std::string_view bytes) {
  uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char byte : bytes) hash = (hash ^ byte) * 1099511628211ULL;
  return hash;
}

// The base of any text arm the server emits. CodeItem keeps its fields
// inline instead of a nested base and returns null; this diagnostic tool
// then skips it rather than printing garbage.
const pipestream::document::v1::TextItemBase* text_item_base(
    const pipestream::document::v1::BaseTextItem& item) {
  switch (item.item_case()) {
    case pipestream::document::v1::BaseTextItem::kTitle: return &item.title().base();
    case pipestream::document::v1::BaseTextItem::kSectionHeader:
      return &item.section_header().base();
    case pipestream::document::v1::BaseTextItem::kListItem: return &item.list_item().base();
    case pipestream::document::v1::BaseTextItem::kFormula: return &item.formula().base();
    case pipestream::document::v1::BaseTextItem::kText: return &item.text().base();
    case pipestream::document::v1::BaseTextItem::kFieldHeading:
      return &item.field_heading().base();
    case pipestream::document::v1::BaseTextItem::kFieldValue:
      return &item.field_value().base();
    case pipestream::document::v1::BaseTextItem::kCode:
    case pipestream::document::v1::BaseTextItem::ITEM_NOT_SET: return nullptr;
  }
  return nullptr;
}

// GRPARSE_STREAM_CLIENT_ITEMS=1 prints one line per emitted item: its label,
// its content layer, and its provenance box.  That is the shape a caller
// needs to diff two servers against each other - two execution providers, two
// layout models - which the per-page counters above cannot show.
void dump_page_items(const pipestream::parse::v1::PageData& page) {
  const auto* labels = pipestream::document::v1::DocItemLabel_descriptor();
  const auto* layers = pipestream::document::v1::ContentLayer_descriptor();
  const auto print = [&](std::string_view kind, const std::string& self_ref, int label, int layer,
                         const pipestream::document::v1::BoundingBox& box) {
    std::println("  item {} {} {} {} [{:.1f}, {:.1f}, {:.1f}, {:.1f}]", kind, self_ref,
                 labels->FindValueByNumber(label)->name(),
                 layers->FindValueByNumber(layer)->name(), box.l(), box.t(), box.r(), box.b());
  };
  for (const auto& text : page.texts()) {
    const auto* base = text_item_base(text);
    if (base == nullptr) continue;
    print("text", base->self_ref(), base->label(), base->content_layer(),
          base->prov().empty() ? pipestream::document::v1::BoundingBox() : base->prov(0).bbox());
  }
  for (const auto& table : page.tables()) {
    print("table", table.self_ref(), table.label(), table.content_layer(),
          table.prov().empty() ? pipestream::document::v1::BoundingBox() : table.prov(0).bbox());
  }
  for (const auto& picture : page.pictures()) {
    print("picture", picture.self_ref(), picture.label(), picture.content_layer(),
          picture.prov().empty() ? pipestream::document::v1::BoundingBox() : picture.prov(0).bbox());
    for (const auto& annotation : picture.annotations()) {
      if (!annotation.has_classification()) continue;
      for (const auto& predicted : annotation.classification().predicted_classes()) {
        std::println("    class {} {:.4f}", predicted.class_name(), predicted.confidence());
      }
    }
  }
}

int main(int argc, char** argv) {
  if (argc != 2 && argc != 3) {
    std::println(stderr, "Usage: grparse-stream-client DOCUMENT_PATH [HOST:PORT]");
    return 64;
  }
  const fs::path pdf = argv[1];
  std::ifstream input(pdf, std::ios::binary);
  if (!input) {
    std::println(stderr, "Could not open document: {:?}", pdf.string());
    return 66;
  }

  const std::string endpoint = argc == 3 ? argv[2] : "localhost:50051";
  // The last message carries the whole document, which for a long deck is
  // far over gRPC's default of 4 MiB.
  grpc::ChannelArguments arguments;
  arguments.SetMaxReceiveMessageSize(-1);
  auto channel = grpc::CreateCustomChannel(endpoint, grpc::InsecureChannelCredentials(), arguments);
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(channel);
  grpc::ClientContext context;
  // GRPARSE_STREAM_CLIENT_DEADLINE_S raises the ten-minute default for long
  // documents: a scan of a few hundred pages recognizes for longer than that.
  long deadline_seconds = 600;
  if (const char* configured = std::getenv("GRPARSE_STREAM_CLIENT_DEADLINE_S")) {
    char* end = nullptr;
    const long value = std::strtol(configured, &end, 10);
    if (end == configured || *end != '\0' || value <= 0) {
      std::println(stderr, "GRPARSE_STREAM_CLIENT_DEADLINE_S must be a positive number of seconds");
      return 64;
    }
    deadline_seconds = value;
  }
  context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(deadline_seconds));
  // Every event line carries ms= since the first chunk went out, so a run
  // shows when each page arrived: pages pushed as they are recognized arrive
  // spread across the parse, a buffered document arrives in one burst.
  const auto started = std::chrono::steady_clock::now();
  const auto elapsed_ms = [started] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 started)
        .count();
  };
  auto stream = client->StreamProcessDocument(&context);
  const std::string document_id = pdf.filename().string();
  const std::string content_type = content_type_for(pdf);
  // The file's size rides the first chunk as total_bytes, so the server
  // reserves the buffer once and refuses an oversized upload before any of
  // it crosses. A size the filesystem cannot report is simply left out.
  std::error_code size_error;
  const std::uintmax_t file_size = fs::file_size(pdf, size_error);
  bool first_chunk = true;
  std::string buffer(1024 * 1024, '\0');
  while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || input.gcount() > 0) {
    pipestream::parse::v1::DocumentChunk chunk;
    chunk.set_document_id(document_id);
    chunk.set_filename(pdf.filename().string());
    chunk.set_content_type(content_type);
    if (first_chunk && !size_error && file_size > 0) {
      chunk.set_total_bytes(static_cast<std::uint64_t>(file_size));
    }
    first_chunk = false;
    chunk.set_data(buffer.data(), input.gcount());
    if (!stream->Write(chunk)) break;
  }
  pipestream::parse::v1::DocumentChunk final_chunk;
  final_chunk.set_document_id(document_id);
  final_chunk.set_filename(pdf.filename().string());
  final_chunk.set_content_type(content_type);
  final_chunk.set_complete(true);
  stream->Write(final_chunk);
  stream->WritesDone();
  const auto upload_ms = elapsed_ms();

  const char* items = std::getenv("GRPARSE_STREAM_CLIENT_ITEMS");
  const bool dump_items = items != nullptr && std::string_view(items) == "1";
  int page_events = 0;
  std::int64_t first_page_ms = -1;
  std::int64_t last_page_ms = -1;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) {
      ++page_events;
      last_page_ms = elapsed_ms();
      if (first_page_ms < 0) first_page_ms = last_page_ms;
      int digital_items = 0;
      int ocr_items = 0;
      for (const auto& offset : event.page().text_offsets()) {
        if (offset.source() == pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF) ++digital_items;
        if (offset.source() == pipestream::parse::v1::TEXT_SOURCE_OCR) ++ocr_items;
      }
      int labelled_items = 0;
      for (const auto& text : event.page().texts()) {
        const auto* base = text_item_base(text);
        if (base != nullptr && base->label() != pipestream::document::v1::DOC_ITEM_LABEL_TEXT) {
          ++labelled_items;
        }
      }
      int filled_cells = 0;
      for (const auto& table : event.page().tables()) {
        for (const auto& cell : table.data().table_cells()) {
          if (!cell.text().empty()) ++filled_cells;
        }
      }
      int picture_images = 0;
      int barcodes = 0;
      for (const auto& picture : event.page().pictures()) {
        if (picture.has_image()) ++picture_images;
        for (const auto& annotation : picture.annotations()) {
          if (annotation.has_barcode()) ++barcodes;
        }
      }
      std::println("page={} text_items={} digital_items={} ocr_items={} labelled={} tables={} "
                   "cells={} pictures={} picture_images={} barcodes={} ms={}",
                   event.page().page_number(), event.page().texts_size(), digital_items,
                   ocr_items, labelled_items, event.page().tables_size(), filled_cells,
                   event.page().pictures_size(), picture_images, barcodes, last_page_ms);
      if (dump_items) {
        const auto& image = event.page().page_meta().image();
        // The preview is the image's bytes (ImageRef.data) or, from a
        // producer that still spells them so, a data: URI.
        if (!image.data().empty() || !image.uri().empty()) {
          std::println("  raster {}x{} preview_fnv1a64={:016x}", image.size().width(),
                       image.size().height(),
                       fingerprint(image.data().empty() ? image.uri() : image.data()));
        }
        dump_page_items(event.page());
      }
    } else if (event.has_repair()) {
      const auto& repair = event.repair();
      std::println("repair renamed={} texts={} groups={} text_count={} body_children={} "
                   "furniture_children={} ms={}",
                   repair.renamed_refs_size(), repair.texts_size(), repair.groups_size(),
                   repair.text_count(),
                   repair.has_body_children() ? repair.body_children().refs_size() : -1,
                   repair.has_furniture_children() ? repair.furniture_children().refs_size()
                                                   : -1,
                   elapsed_ms());
    } else if (event.has_complete()) {
      std::println("complete total_pages={} ms={} upload_ms={} first_page_ms={} last_page_ms={}",
                   event.total_pages(), elapsed_ms(), upload_ms, first_page_ms, last_page_ms);
    }
  }
  const grpc::Status status = stream->Finish();
  if (!status.ok()) {
    std::println(stderr, "StreamProcessDocument failed: {}", status.error_message());
    return 1;
  }
  return page_events == 0 ? 1 : 0;
}
