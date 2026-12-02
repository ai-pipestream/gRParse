// DocLang archive (.dclx) write and load parity (#516) with docling-core
// #1080 (ede3b17) and #993 (f347b36). Tests render_dclx on blank, offset, and
// sparse pages, verifies loopback ConvertSource (.dclx -> COLLECTOR_XML) keeps
// images in memory / data: URIs without writing a sibling folder, and when
// GRPARSE_E2E_XML_TARGET names a running grpc-xml process, exercises full
// write -> load -> resave .dclx round-trips over gRPC protobuf.

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <unistd.h>
#include <zlib.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "ai/pipestream/xml/v1/xml_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/image_ref.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace xmlv1 = ai::pipestream::xml::v1;

namespace {

using grparse_test::add_page;
using grparse_test::add_paragraph;
using grparse_test::add_picture;
using grparse_test::add_prov;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

std::string png_bytes(int w, int h, unsigned char shade) {
  const cv::Mat img(h, w, CV_8UC3, cv::Scalar(shade, shade + 10, shade + 20));
  std::vector<unsigned char> encoded;
  require(cv::imencode(".png", img, encoded), "encodes PNG");
  return std::string(encoded.begin(), encoded.end());
}

std::uint16_t u16_le(const std::string& s, size_t off) {
  return static_cast<std::uint16_t>(static_cast<unsigned char>(s[off]) |
                                    (static_cast<unsigned char>(s[off + 1]) << 8));
}

std::uint32_t u32_le(const std::string& s, size_t off) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(s[off])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[off + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[off + 2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[off + 3])) << 24);
}

std::map<std::string, std::string> unzip_members(const std::string& zip) {
  std::map<std::string, std::string> out;
  const size_t eocd = zip.rfind("PK\x05\x06");
  require(eocd != std::string::npos, "ZIP has EOCD");
  const std::uint16_t entries = u16_le(zip, eocd + 10);
  size_t cd = u32_le(zip, eocd + 16);
  for (std::uint16_t i = 0; i < entries; ++i) {
    require(zip.substr(cd, 4) == "PK\x01\x02", "central directory signature");
    const std::uint16_t method = u16_le(zip, cd + 10);
    const std::uint32_t comp_size = u32_le(zip, cd + 20);
    const std::uint32_t uncomp_size = u32_le(zip, cd + 24);
    const std::uint16_t name_len = u16_le(zip, cd + 28);
    const std::uint16_t extra_len = u16_le(zip, cd + 30);
    const std::uint16_t comment_len = u16_le(zip, cd + 32);
    const std::uint32_t local_off = u32_le(zip, cd + 42);
    const std::string name = zip.substr(cd + 46, name_len);
    const size_t data_off =
        local_off + 30 + u16_le(zip, local_off + 26) + u16_le(zip, local_off + 28);
    if (method == 0) {
      out.emplace(name, zip.substr(data_off, comp_size));
    } else {
      require(method == 8, "stored or deflate");
      std::string inflated(uncomp_size, '\0');
      z_stream zs{};
      require(inflateInit2(&zs, -MAX_WBITS) == Z_OK, "inflateInit2");
      zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zip.data() + data_off));
      zs.avail_in = comp_size;
      zs.next_out = reinterpret_cast<Bytef*>(inflated.data());
      zs.avail_out = uncomp_size;
      const int rc = inflate(&zs, Z_FINISH);
      inflateEnd(&zs);
      require(rc == Z_STREAM_END, "inflate finishes");
      out.emplace(name, std::move(inflated));
    }
    cd += 46 + name_len + extra_len + comment_len;
  }
  return out;
}

size_t count_occurrences(const std::string& haystack, const std::string& needle) {
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

docv1::Document four_page_doc(const std::vector<int>& content_pages,
                              const std::vector<std::string>& page_pngs) {
  docv1::Document doc = base_document("four_pages.pdf");
  for (int p = 1; p <= 4; ++p) {
    auto* page = add_page(&doc, p, 100, 100);
    page->mutable_image()->set_mimetype("image/png");
    page->mutable_image()->set_data(page_pngs[static_cast<size_t>(p - 1)]);
  }
  for (int p : content_pages) {
    add_paragraph(&doc, "#/body", "text on page " + std::to_string(p));
    auto* base = doc.mutable_texts(doc.texts_size() - 1)->mutable_text()->mutable_base();
    add_prov(base->mutable_prov(), p, 1, 1, 2, 2);
  }
  return doc;
}

void verify_write_empty_and_offset_pages() {
  const std::vector<std::string> pngs = {png_bytes(8, 8, 10), png_bytes(8, 8, 40),
                                         png_bytes(8, 8, 70), png_bytes(8, 8, 100)};
  const std::vector<std::vector<int>> cases = {
      {1, 2, 3, 4}, {1, 2, 3}, {2, 3, 4}, {1, 3, 4}, {1, 4}, {3}, {}};
  for (const auto& content_pages : cases) {
    const docv1::Document doc = four_page_doc(content_pages, pngs);
    const auto members = unzip_members(grparse::render_dclx(doc));
    require_equal(count_occurrences(members.at("document.xml"), "<page_break/>"), std::size_t{3},
                  "4 declared pages always emit 3 <page_break/> elements");
    for (int p = 1; p <= 4; ++p) {
      require_equal(members.at("pages/" + std::to_string(p) + ".png"),
                    pngs[static_cast<size_t>(p - 1)], "page image aligned");
    }
  }

  // Offset start > 1 and large gap: pages {3, 1000} become pages/1.png and
  // pages/2.png with 1 <page_break/> (not 997), and an imageless first declared
  // page still advances archive_page_no so the second declared page is pages/2.png.
  {
    docv1::Document offset = base_document("offset.pdf");
    auto* p3 = add_page(&offset, 3, 100, 100);
    p3->mutable_image()->set_mimetype("image/png");
    p3->mutable_image()->set_data(pngs[0]);
    auto* p1000 = add_page(&offset, 1000, 100, 100);
    p1000->mutable_image()->set_mimetype("image/png");
    p1000->mutable_image()->set_data(pngs[1]);
    add_paragraph(&offset, "#/body", "first");
    add_prov(offset.mutable_texts(0)->mutable_text()->mutable_base()->mutable_prov(), 3, 1, 1, 2,
             2);
    add_paragraph(&offset, "#/body", "second");
    add_prov(offset.mutable_texts(1)->mutable_text()->mutable_base()->mutable_prov(), 1000, 1, 1,
             2, 2);

    const auto members = unzip_members(grparse::render_dclx(offset));
    require(members.contains("pages/1.png") && members.contains("pages/2.png") &&
                !members.contains("pages/3.png") && !members.contains("pages/1000.png"),
            "archive page files are numbered consecutively from 1");
    require_equal(members.at("pages/1.png"), pngs[0], "first declared page at pages/1.png");
    require_equal(members.at("pages/2.png"), pngs[1], "second declared page at pages/2.png");
    require_equal(count_occurrences(members.at("document.xml"), "<page_break/>"), std::size_t{1},
                  "page breaks bounded by declared page count");
  }
  {
    docv1::Document missing_first_img = base_document("imageless-first.pdf");
    add_page(&missing_first_img, 1, 100, 100);
    auto* p2 = add_page(&missing_first_img, 2, 100, 100);
    p2->mutable_image()->set_mimetype("image/png");
    p2->mutable_image()->set_data(pngs[2]);
    const auto members = unzip_members(grparse::render_dclx(missing_first_img));
    require(!members.contains("pages/1.png") && members.contains("pages/2.png"),
            "an imageless declared page still reserves its archive_page_no slot");
  }
}

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

struct BoundService {
  std::unique_ptr<grpc::Server> server;
  int port = 0;
  explicit BoundService(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to start service");
  }
  ~BoundService() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

class FakeDclxXmlService final : public xmlv1::XmlParseService::Service {
 public:
  std::string page1_png;
  std::string page2_png;
  std::string pic_png;

  grpc::Status ParseXml(
      grpc::ServerContext* /*ctx*/,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream) override {
    xmlv1::ParseXmlRequest req;
    while (stream->Read(&req)) {
    }
    docv1::Document doc = base_document("loaded");
    auto* p1 = add_page(&doc, 1, 8, 8);
    p1->mutable_image()->set_mimetype("image/png");
    p1->mutable_image()->set_data(page1_png);
    auto* p2 = add_page(&doc, 2, 8, 8);
    p2->mutable_image()->set_mimetype("image/png");
    p2->mutable_image()->set_data(page2_png);
    auto* pic = add_picture(&doc, "#/body", "");
    pic->mutable_image()->set_mimetype("image/png");
    pic->mutable_image()->set_data(pic_png);
    add_prov(pic->mutable_prov(), 2, 0, 0, 4, 4);

    xmlv1::ParseXmlResponse doc_ev;
    *doc_ev.mutable_document() = std::move(doc);
    stream->Write(doc_ev);

    xmlv1::ParseXmlResponse status_ev;
    status_ev.mutable_status()->set_dialect(xmlv1::XML_DIALECT_DCLX);
    stream->Write(status_ev);
    return grpc::Status::OK;
  }
};

parsev1::ConvertDocumentResponse convert_dclx(parsev1::ParseService::Stub& stub,
                                              const std::string& filename,
                                              const std::string& dclx_bytes) {
  parsev1::ConvertSourceRequest req;
  auto* file = req.mutable_request()->add_sources()->mutable_file();
  file->set_filename(filename);
  file->set_base64_string(grparse::encode_base64(dclx_bytes.data(), dclx_bytes.size()));
  auto* options = req.mutable_request()->mutable_options();
  options->add_from_formats(parsev1::INPUT_FORMAT_DCLX);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_DOCLANG);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_DCLX);
  options->set_image_export_mode(parsev1::IMAGE_REF_MODE_REFERENCED);

  parsev1::ConvertSourceResponse resp;
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
  const grpc::Status status = stub.ConvertSource(&ctx, req, &resp);
  require(status.ok(), "ConvertSource(.dclx) succeeds: " + status.error_message());
  return resp.response();
}

void verify_loopback_dclx_load_writes_no_sibling_dir_and_keeps_bytes() {
  FakeDclxXmlService fake_xml;
  fake_xml.page1_png = png_bytes(8, 8, 15);
  fake_xml.page2_png = png_bytes(8, 8, 95);
  fake_xml.pic_png = png_bytes(4, 4, 55);
  BoundService xml_server(&fake_xml);

  grparse::CollectorTargets targets;
  targets.xml = xml_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("grparse-dclx-516-" + std::to_string(::getpid()));
  std::filesystem::create_directories(tmp_dir);
  const auto archive_path = tmp_dir / "two_pages.dclx";
  const std::string archive_bytes = grparse::render_dclx(base_document("seed.pdf"));
  {
    std::ofstream out(archive_path, std::ios::binary);
    out.write(archive_bytes.data(), static_cast<std::streamsize>(archive_bytes.size()));
  }

  const auto resp = convert_dclx(*stub, "two_pages.dclx", archive_bytes);
  require(!std::filesystem::exists(tmp_dir / "two_pages_artifacts"),
          "loading .dclx creates no sibling _artifacts directory");
  std::filesystem::remove_all(tmp_dir);

  const auto& loaded = resp.document().doc();
  require_equal(loaded.pages().at(1).image().data(), fake_xml.page1_png, "page 1 bytes in memory");
  require_equal(loaded.pages().at(2).image().data(), fake_xml.page2_png, "page 2 bytes in memory");
  require_equal(loaded.pictures(0).image().data(), fake_xml.pic_png, "picture bytes in memory");
  require(grparse::image_uri(loaded.pictures(0).image()).starts_with("data:image/png;base64,"),
          "in-memory image spells as data: URI when exported");

  const auto resaved = unzip_members(resp.document().exports().dclx());
  require_equal(resaved.at("pages/1.png"), fake_xml.page1_png, "resaved pages/1.png verbatim");
  require_equal(resaved.at("pages/2.png"), fake_xml.page2_png, "resaved pages/2.png verbatim");
}

void verify_live_grpc_xml_round_trip(const std::string& xml_target) {
  std::println("dclx-archive-parity-test: running live e2e against grpc-xml at {}", xml_target);
  grparse::CollectorTargets targets;
  targets.xml = xml_target;
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto channel = grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseService::NewStub(channel);

  const std::vector<std::string> pngs = {png_bytes(10, 12, 20), png_bytes(10, 12, 60),
                                         png_bytes(10, 12, 100), png_bytes(10, 12, 140)};
  const std::string pic_png = png_bytes(6, 6, 180);

  // 1. Blank middle page (page 2 has no content; picture and text on page 3).
  {
    docv1::Document src = four_page_doc({1, 3, 4}, pngs);
    auto* pic = add_picture(&src, "#/body", "");
    pic->mutable_image()->set_mimetype("image/png");
    pic->mutable_image()->set_data(pic_png);
    add_prov(pic->mutable_prov(), 4, 1, 1, 4, 4);

    const std::string dclx = grparse::render_dclx(src);
    const auto resp = convert_dclx(*stub, "blank_middle.dclx", dclx);
    const auto& loaded = resp.document().doc();
    require_equal(loaded.pages_size(), 4, "all 4 pages survive load including blank page 2");
    for (int p = 1; p <= 4; ++p) {
      require_equal(loaded.pages().at(p).image().data(), pngs[static_cast<size_t>(p - 1)],
                    "loaded page image matches stored bytes verbatim");
    }
    require_equal(loaded.texts_size(), 3, "three text items");
    require_equal(loaded.texts(0).text().base().prov(0).page_no(), 1, "first text on page 1");
    require_equal(loaded.texts(1).text().base().prov(0).page_no(), 3, "second text on page 3");
    require_equal(loaded.texts(2).text().base().prov(0).page_no(), 4, "third text on page 4");
    require_equal(loaded.pictures(0).image().data(), pic_png, "picture asset bytes verbatim");
  }

  // 2. First page != 1 and gap ({2, 5}): numbered from 1 on write and load;
  // gaps and first page != 1 are not preserved on load (#993).
  {
    docv1::Document offset = base_document("offset.pdf");
    for (auto [p, idx] : {std::pair{2, 0}, std::pair{5, 1}}) {
      auto* page = add_page(&offset, p, 10, 12);
      page->mutable_image()->set_mimetype("image/png");
      page->mutable_image()->set_data(pngs[static_cast<size_t>(idx)]);
      add_paragraph(&offset, "#/body", "text on " + std::to_string(p));
      add_prov(offset.mutable_texts(offset.texts_size() - 1)->mutable_text()->mutable_base()->mutable_prov(),
               p, 1, 1, 2, 2);
    }
    const std::string dclx = grparse::render_dclx(offset);
    const auto resp = convert_dclx(*stub, "offset.dclx", dclx);
    const auto& loaded = resp.document().doc();
    require_equal(loaded.pages_size(), 2, "two pages numbered 1 and 2 on load");
    require(loaded.pages().contains(1) && loaded.pages().contains(2) && !loaded.pages().contains(5),
            "gaps and first page != 1 are not preserved on load");
    require_equal(loaded.pages().at(1).image().data(), pngs[0], "first offset page at page 1");
    require_equal(loaded.pages().at(2).image().data(), pngs[1], "second offset page at page 2");
    require_equal(loaded.texts(0).text().base().prov(0).page_no(), 1, "page 2 text becomes page 1");
    require_equal(loaded.texts(1).text().base().prov(0).page_no(), 2, "page 5 text becomes page 2");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "dclx-archive-parity-test", "all dclx archive parity checks passed", {[] {
        verify_write_empty_and_offset_pages();
        verify_loopback_dclx_load_writes_no_sibling_dir_and_keeps_bytes();
        const char* live_xml = std::getenv("GRPARSE_E2E_XML_TARGET");
        if (live_xml != nullptr && *live_xml != '\0') {
          verify_live_grpc_xml_round_trip(live_xml);
        }
      }});
}
