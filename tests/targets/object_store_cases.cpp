// The object store target: its signatures, its uploads and what it refuses.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <grpcpp/grpcpp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../../src/targets/s3_client.h"
#include "../../src/targets/s3_uploader.h"
#include "../../src/targets/sha256.h"
#include "../../src/targets/sigv4.h"
#include "../../src/targets/target_step.h"
#include "support/check.h"

namespace targets_test {

// The digests are the bundle's own identity, so they are held to the
// published vectors rather than to themselves.
void verify_sha256_matches_the_published_vectors() {
  require(targets::sha256_hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256 of the empty input");
  require(targets::sha256_hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256 of 'abc' (FIPS 180-4 example)");
  require(targets::sha256_hex(
              "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "SHA-256 of the two-block FIPS 180-4 example");
  require(targets::sha256_hex(std::string(1000000, 'a')) ==
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
          "SHA-256 of a million 'a' characters");
}

// Pieces fed one at a time hash as the whole does, and an empty piece (a
// default string_view, whose data() is null) adds nothing: with a block
// partly filled it reached memcpy as a null source, which the sanitizer
// battery reports as undefined.
void verify_sha256_takes_pieces_including_empty_ones() {
  targets::Sha256 pieces;
  pieces.update("a");
  pieces.update(std::string_view());
  pieces.update("bc");
  pieces.update(std::string_view());
  require(pieces.hex_digest() ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "'a', nothing, 'bc' and nothing hash as 'abc'");
  targets::Sha256 empty_only;
  empty_only.update(std::string_view());
  require(empty_only.hex_digest() == targets::sha256_hex(""),
          "a hash fed only an empty piece is the hash of the empty input");
}

// The AWS "get-vanilla" signature test vector, end to end: canonical request,
// string to sign, and Authorization header.
void verify_sigv4_matches_the_published_vector() {
  targets::SigV4Request request;
  request.method = "GET";
  request.canonical_uri = "/";
  request.headers = {{"Host", "example.amazonaws.com"},
                     {"X-Amz-Date", "20150830T123600Z"}};
  request.payload_sha256_hex = targets::sha256_hex("");
  request.region = "us-east-1";
  request.service = "service";
  request.amz_date = "20150830T123600Z";

  const std::string canonical = targets::canonical_request(request);
  require(canonical ==
              "GET\n/\n\nhost:example.amazonaws.com\nx-amz-date:20150830T123600Z\n\n"
              "host;x-amz-date\n"
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "canonical request:\n" + canonical);
  require(targets::sha256_hex(canonical) ==
              "bb579772317eb040ac9ed261061d46c1f17a8133879d6129b6e1c25292927e63",
          "the canonical request must hash to the published value");
  require(targets::string_to_sign(request) ==
              "AWS4-HMAC-SHA256\n20150830T123600Z\n20150830/us-east-1/service/aws4_request\n"
              "bb579772317eb040ac9ed261061d46c1f17a8133879d6129b6e1c25292927e63",
          "string to sign:\n" + targets::string_to_sign(request));
  require(targets::to_hex(targets::signing_key("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY",
                                               "20150830", "us-east-1", "service")) ==
              "938127b5336810ddb6a5d6af445fcac9e371f9ed418ed386b022aed82901be75",
          "the derived signing key must match the published value");

  const std::string authorization = targets::authorization_header(
      "AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", request);
  require(authorization ==
              "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
              "SignedHeaders=host;x-amz-date, "
              "Signature=5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31",
          "authorization: " + authorization);
}

// A session token is an ordinary signed header. The inputs are the AWS SigV4
// test suite's "post-sts-header-after" request; the expected canonical request
// digest and signature were cross-checked with an independent Python
// (hmac/hashlib) implementation of the specification.
void verify_sigv4_signs_the_session_token() {
  const std::string token =
      "AQoDYXdzEPT//////////wEXAMPLEtc764bNrC9SAPBSM22wDOk4x4HIZ8j4FZTwdQWLWsKWHGBuFqwAeMicRX"
      "mxfpSPfIeoIYRqTflfKD8YUuwthAx7mSEI/qkPpKPi/kMcGdQrmGdeehM4IC1NtBmUpp2wUE8phUZampKsburE"
      "Dy0KPkyQDYwT7WZ0wq5VSXDvp75YU9HFvlRd8Tx6q6fE8YQcHNVXAkiY9q6d+xo0rKwT38xVqr7ZD0u0iPPkUL"
      "64lIZbqBAz+scqKmlzm8FDrypNC9Yjc8fPOLn9FX9KSYvKTr4rvx3iSIlTJabIQwj2ICCR/oLxBA==";
  const std::string secret = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  targets::SigV4Request request;
  request.method = "POST";
  request.canonical_uri = "/";
  // The order s3_client.cpp builds them in: the token is appended last, and
  // the signer must still sort it into place.
  request.headers = {{"host", "example.amazonaws.com"},
                     {"x-amz-date", "20150830T123600Z"},
                     {"x-amz-security-token", token}};
  request.payload_sha256_hex = targets::sha256_hex("");
  request.region = "us-east-1";
  request.service = "service";
  request.amz_date = "20150830T123600Z";

  const std::string canonical = targets::canonical_request(request);
  require(canonical.contains("\nx-amz-security-token:" + token + "\n"),
          "the token is a canonical header:\n" + canonical);
  require(targets::sha256_hex(canonical) ==
              "c237e1b440d4c63c32ca95b5b99481081cb7b13c7e40434868e71567c1a882f6",
          "the canonical request must hash to the expected value");

  const std::string authorization =
      targets::authorization_header("AKIDEXAMPLE", secret, request);
  require(authorization.contains("SignedHeaders=host;x-amz-date;x-amz-security-token,"),
          "the token is among the signed headers: " + authorization);
  require(!authorization.contains(secret), "the secret never appears in the header");
  require(!authorization.contains(token), "the token value is not in the header");
  require(authorization ==
              "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
              "SignedHeaders=host;x-amz-date;x-amz-security-token, "
              "Signature=85d96828115b5dc0cfc3bd16ad9e210dd772bbebba041836c64533a82be05ead",
          "authorization: " + authorization);
}

void verify_region_comes_from_the_endpoint() {
  require(targets::region_for_endpoint("https://s3.eu-west-1.amazonaws.com") == "eu-west-1",
          "a regional AWS endpoint names its region");
  require(targets::region_for_endpoint("bucket.s3.us-west-2.amazonaws.com") == "us-west-2",
          "a virtual-host AWS endpoint names its region");
  require(targets::region_for_endpoint("https://s3.amazonaws.com") == "us-east-1",
          "the regionless AWS endpoint defaults");
  require(targets::region_for_endpoint("http://127.0.0.1:9000") == "us-east-1",
          "a store that encodes no region defaults");
  require(targets::region_for_endpoint("https://s3-us-west-2.amazonaws.com") == "us-west-2",
          "the legacy dash-style endpoint names its region inside the label");
  require(targets::region_for_endpoint("bucket.s3.dualstack.us-east-2.amazonaws.com") ==
              "us-east-2",
          "the dualstack qualifier is not a region");
  require(targets::region_for_endpoint("s3-fips.us-gov-west-1.amazonaws.com") == "us-gov-west-1",
          "the fips qualifier is not a region either");
  require(targets::region_for_endpoint("s3-external-1.amazonaws.com") == "us-east-1",
          "s3-external-1 is the us-east-1 default");
}

void verify_explicit_region_overrides_endpoint() {
  targets::S3Config config;
  config.endpoint = "https://s3.amazonaws.com";
  config.access_key = "AKID";
  config.secret_key = "SECRET";
  config.bucket = "bucket";
  config.region = "us-east-2";
  targets::S3Client client(config);
  require(client.signing_region() == "us-east-2",
          "an explicit S3Target.region wins over endpoint inference");
}

namespace {

// A single-threaded HTTP/1.1 origin that accepts PUTs, remembers them, and
// answers with an ETag. Enough of a store to prove the client's wire shape;
// it verifies no signature, which is what the known-answer test above is for.
class FakeStore final {
 public:
  struct Request {
    std::string method;
    std::string path;
    std::string authorization;
    std::string content_sha;
    std::string session_token;
    std::string body;
    bool accepted = true;
  };

  // `refuse_suffix`, when set, answers 403 to every path ending in it.
  explicit FakeStore(std::string refuse_suffix = {}) : refuse_suffix_(std::move(refuse_suffix)) {

    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listener_ >= 0, "fake store could not open a socket");
    const int reuse = 1;
    ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    require(::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
            "fake store could not bind");
    require(::listen(listener_, 64) == 0, "fake store could not listen");
    socklen_t length = sizeof(address);
    require(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0,
            "fake store could not name its port");
    port_ = ::ntohs(address.sin_port);
    worker_ = std::thread([this] { serve(); });
  }

  ~FakeStore() {
    stopping_.store(true);
    worker_.join();
    ::close(listener_);
  }

  FakeStore(const FakeStore&) = delete;
  FakeStore& operator=(const FakeStore&) = delete;

  int port() const { return port_; }

  std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

  std::vector<Request> received() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return received_;
  }

  // The ETag this store answers a body with: derived from the body, so a test
  // can predict it without the store telling it.
  static std::string etag_for(const std::string& body) {
    return "\"" + targets::sha256_hex(body).substr(0, 32) + "\"";
  }

 private:
  void serve() {
    while (!stopping_.load()) {
      pollfd waiting{listener_, POLLIN, 0};
      if (::poll(&waiting, 1, 50) <= 0) continue;
      const int connection = ::accept(listener_, nullptr, nullptr);
      if (connection < 0) continue;
      handle(connection);
      ::close(connection);
    }
  }

  // Reads one request and answers it. Only what an object PUT sends: a
  // request line, headers, and a Content-Length body.
  void handle(int connection) {
    std::string buffer;
    size_t header_end = std::string::npos;
    while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos) {
      if (!read_more(connection, &buffer)) return;
    }
    const std::string head = buffer.substr(0, header_end);
    Request request;
    const size_t line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const size_t method_end = line.find(' ');
    const size_t path_end = line.find(' ', method_end + 1);
    request.method = line.substr(0, method_end);
    request.path = line.substr(method_end + 1, path_end - method_end - 1);
    request.authorization = header_value(head, "authorization");
    request.content_sha = header_value(head, "x-amz-content-sha256");
    request.session_token = header_value(head, "x-amz-security-token");
    const std::string length = header_value(head, "content-length");
    const size_t expected = length.empty() ? 0 : std::stoul(length);

    std::string body = buffer.substr(header_end + 4);
    while (body.size() < expected) {
      std::string more;
      if (!read_more(connection, &more)) return;
      body += more;
    }
    request.body = body.substr(0, expected);

    request.accepted = refuse_suffix_.empty() || !request.path.ends_with(refuse_suffix_);
    const std::string response =
        request.accepted
            ? "HTTP/1.1 200 OK\r\nETag: " + etag_for(request.body) +
                  "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
            : std::string("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n"
                          "Connection: close\r\n\r\n");
    // Recorded before the answer goes out: a client that has its response is
    // free to finish, and the test reads this list the moment the last one
    // does.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      received_.push_back(std::move(request));
    }
    ::send(connection, response.data(), response.size(), MSG_NOSIGNAL);
  }

  static bool read_more(int connection, std::string* buffer) {
    char chunk[4096];
    const ssize_t read = ::recv(connection, chunk, sizeof(chunk), 0);
    if (read <= 0) return false;
    buffer->append(chunk, static_cast<size_t>(read));
    return true;
  }

  static std::string header_value(const std::string& head, std::string_view name) {
    std::string lowered;
    lowered.reserve(head.size());
    for (const char character : head) {
      lowered.push_back(static_cast<char>(
          std::tolower(static_cast<unsigned char>(character))));
    }
    const std::string needle = "\r\n" + std::string(name) + ":";
    const size_t start = lowered.find(needle);
    if (start == std::string::npos) return {};
    const size_t value = start + needle.size();
    // The head was cut at the blank line, so its last header has no trailing
    // separator to find.
    const size_t end = std::min(head.find("\r\n", value), head.size());
    std::string_view found(head.data() + value, end - value);
    while (!found.empty() && (found.front() == ' ' || found.front() == '\t')) {
      found.remove_prefix(1);
    }
    return std::string(found);
  }

  std::string refuse_suffix_;
  mutable std::mutex mutex_;
  std::vector<Request> received_;
  std::atomic<bool> stopping_{false};
  std::thread worker_;
  int listener_ = -1;
  int port_ = 0;
};

}  // namespace

// Every bundle member lands as its own object, under the configured prefix,
// with the ETag the store returned.
void verify_uploads_land_as_objects() {
  const docv1::Document document = sample_document("uploads");
  const auto files = sample_bundle(document);

  FakeStore store;
  targets::S3Config config;
  config.endpoint = store.endpoint();
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";
  config.key_prefix = "docs/sample/";
  config.verify_ssl = false;

  const auto objects = targets::upload_bundle(config, files);
  require(objects.size() == files.size(), "every member must become an object");
  for (size_t index = 0; index < files.size(); ++index) {
    require(objects[index].key == "docs/sample/" + files[index].path,
            "objects carry the prefix and the member path: " + objects[index].key);
    require(objects[index].size_bytes == files[index].bytes.size(),
            "objects report the member's own size");
    require(objects[index].etag == FakeStore::etag_for(files[index].bytes),
            "objects report the ETag the store answered with: " + objects[index].etag);
  }

  const auto received = store.received();
  require(received.size() == files.size(), "the store saw one request per member");
  for (const auto& request : received) {
    require(request.method == "PUT", "members are written with PUT");
    require(request.path.starts_with("/conversions/docs/sample/"),
            "the path is bucket then key: " + request.path);
    require(request.authorization.starts_with(
                "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/"),
            "the request is signature v4 signed: " + request.authorization);
    require(request.authorization.contains("/us-east-1/s3/aws4_request"),
            "the credential scope names the region and the service");
    require(request.authorization.contains(
                "SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date"),
            "the signed headers are the ones the request carries");
    require(request.authorization.contains(", Signature="),
            "the header carries a signature");
    require(request.content_sha == targets::sha256_hex(request.body),
            "the payload hash header describes the body actually sent");
    // The secret is signing material and nothing else: it must never reach
    // the wire, in any header.
    require(!request.authorization.contains(config.secret_key),
            "the secret key must never appear on the wire");
  }

  const auto written = std::ranges::find(received, "/conversions/docs/sample/manifest.json",
                                         &FakeStore::Request::path);
  require(written != received.end(), "the manifest is one of the objects");
  require(written->body == member(files, "manifest.json").bytes,
          "the stored manifest is the bundle's own");
}

// A store that refuses fails the whole delivery, and the failure names the
// key without naming the credentials that signed for it.
void verify_a_refused_upload_fails_without_leaking() {
  const docv1::Document document = sample_document("refused");
  const auto files = sample_bundle(document);

  targets::S3Config config;
  // Port zero never accepts, so every member fails at connect.
  config.endpoint = "http://127.0.0.1:1";
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";

  bool refused = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const std::exception& error) {
    refused = true;
    const std::string message = error.what();
    require(!message.contains(config.secret_key),
            "a failure must not quote the secret key");
    require(!message.contains(config.access_key),
            "a failure must not quote the access key");
    require(message.contains("s3 target could not write"),
            "a failure names what it could not do: " + message);
  }
  require(refused, "an unreachable store must fail the delivery");
}

// A batch that fails partway still reports what it wrote: those objects are
// in the store whatever became of the rest.
void verify_a_partial_failure_reports_the_written_objects() {
  const docv1::Document document = sample_document("partial");
  const auto files = sample_bundle(document);

  FakeStore store("/manifest.json");
  targets::S3Config config;
  config.endpoint = store.endpoint();
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";
  config.verify_ssl = false;

  bool failed = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const targets::UploadFailure& failure) {
    failed = true;
    require(std::string(failure.what()).contains("manifest.json"),
            "the failure names the refused key: " + std::string(failure.what()));
    const auto received = store.received();
    size_t accepted = 0;
    for (const auto& request : received) accepted += request.accepted ? 1 : 0;
    require(failure.written().size() == accepted,
            "every object the store accepted is reported, and nothing else");
    for (const auto& object : failure.written()) {
      require(object.key != "manifest.json", "the refused member is not reported");
      require(std::ranges::any_of(received,
                                  [&object](const FakeStore::Request& request) {
                                    return request.accepted &&
                                           request.path == "/conversions/" + object.key;
                                  }),
              "a reported object is one the store accepted: " + object.key);
    }
  }
  require(failed, "a refused member fails the batch");
}

// A session token never crosses the wire in cleartext: an http endpoint is
// refused before any request is made.
void verify_session_token_is_refused_over_http() {
  const docv1::Document document = sample_document("session");
  const auto files = sample_bundle(document);

  FakeStore store;
  targets::S3Config config;
  config.endpoint = store.endpoint();
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";
  config.verify_ssl = false;
  config.session_token = "session-token-that-must-not-leak";

  bool refused = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const std::invalid_argument& cleartext) {
    refused = true;
    require(!std::string(cleartext.what()).contains(config.session_token),
            "the refusal must not quote the token");
  }
  require(refused, "a session token over http must be refused");
  require(store.received().empty(), "the store saw no request at all");
}

// Nor is it sent to a peer whose certificate went unchecked, https or not.
void verify_session_token_is_refused_without_verification() {
  const docv1::Document document = sample_document("unverified");
  const auto files = sample_bundle(document);

  targets::S3Config config;
  // Nothing listens here: the refusal must come before any connection.
  config.endpoint = "https://127.0.0.1:1";
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";
  config.verify_ssl = false;
  config.session_token = "session-token-that-must-not-leak";

  bool refused = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const std::invalid_argument& unverified) {
    refused = true;
    const std::string message = unverified.what();
    require(message.contains("verify_ssl"), "the refusal names the setting: " + message);
    require(!message.contains(config.session_token), "the refusal must not quote the token");
  }
  require(refused, "a session token with verify_ssl false must be refused");
}

namespace {

// Sets an environment variable for one scope and puts the old value back.
class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    if (const char* old = std::getenv(name); old != nullptr) old_ = old;
    if (value == nullptr) {
      ::unsetenv(name);
    } else {
      ::setenv(name, value, 1);
    }
  }
  ~ScopedEnv() {
    if (old_.has_value()) {
      ::setenv(name_.c_str(), old_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string name_;
  std::optional<std::string> old_;
};

}  // namespace

// The server's own identity only signs for a peer whose certificate is
// checked: a caller who turns verification off is refused before any request,
// while the same target with verification on goes through.
void verify_ambient_credentials_need_verification() {
  const ScopedEnv opt_in("GRPARSE_S3_AMBIENT_CREDENTIALS", "1");
  const ScopedEnv access("AWS_ACCESS_KEY_ID", "AKIAIOSFODNN7EXAMPLE");
  const ScopedEnv secret("AWS_SECRET_ACCESS_KEY", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY");
  const ScopedEnv token("AWS_SESSION_TOKEN", nullptr);

  const parsev1::ConvertDocumentResponse converted =
      sample_conversion(sample_document("ambient"));
  FakeStore store;
  parsev1::Target target;
  target.mutable_s3()->set_endpoint(store.endpoint());
  target.mutable_s3()->set_bucket("conversions");

  target.mutable_s3()->set_verify_ssl(false);
  parsev1::TargetResult refused_result;
  const grpc::Status refused = targets::deliver(target, converted, &refused_result);
  require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "ambient credentials with verify_ssl false are refused: " + refused.error_message());
  require(refused.error_message().contains("verify_ssl"),
          "the refusal names the setting: " + refused.error_message());
  require(store.received().empty(), "the store saw no request at all");

  // Nor over cleartext, even to a listed endpoint with verification on:
  // the access key ID would cross the wire readable and replayable.
  const ScopedEnv listed("GRPARSE_S3_AMBIENT_ENDPOINTS", store.endpoint().c_str());
  target.mutable_s3()->clear_verify_ssl();
  parsev1::TargetResult result;
  const grpc::Status cleartext = targets::deliver(target, converted, &result);
  require(cleartext.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              cleartext.error_message().contains("not https"),
          "ambient credentials over http are refused: " + cleartext.error_message());
  require(store.received().empty(), "the store still saw no request");

  // The control: the request's own credentials still sign for the same
  // http store.
  target.mutable_s3()->set_access_key("AKIAIOSFODNN7EXAMPLE");
  target.mutable_s3()->set_secret_key("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY");
  const grpc::Status delivered = targets::deliver(target, converted, &result);
  require(delivered.ok(), "request credentials still deliver over http: " +
                              delivered.error_message());
  require(!store.received().empty(), "the store saw the upload");
}

// The endpoint goes into the URL and the signed Host header: userinfo and
// control characters are refused before any request.
void verify_endpoint_hygiene() {
  const parsev1::ConvertDocumentResponse converted =
      sample_conversion(sample_document("hygiene"));
  for (const char* endpoint : {"https://user:pw@s3.example.test", "https://s3.example.test\r\nX: y",
                               "https://s3.example .test"}) {
    parsev1::Target target;
    target.mutable_s3()->set_endpoint(endpoint);
    target.mutable_s3()->set_bucket("conversions");
    target.mutable_s3()->set_access_key("AKIAIOSFODNN7EXAMPLE");
    target.mutable_s3()->set_secret_key("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY");
    parsev1::TargetResult result;
    const grpc::Status refused = targets::deliver(target, converted, &result);
    require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            std::string("an endpoint with userinfo or a control character is refused: ") +
                refused.error_message());
  }
}

void verify_incomplete_targets_are_rejected() {
  const docv1::Document document = sample_document("incomplete");
  const auto files = sample_bundle(document);
  targets::S3Config config;
  config.endpoint = "http://127.0.0.1:1";
  config.bucket = "conversions";
  bool rejected = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const std::invalid_argument& missing) {
    rejected = true;
    require(std::string(missing.what()).contains("access key"),
            "the rejection names the missing field");
  }
  require(rejected, "an S3 target without credentials must be rejected");
}

// The fake stores below listen on loopback, which the public-peer guard
// refuses unless the deployment allows private endpoints. This test proves
// the refusal; main() allows them for the rest.
void verify_a_loopback_store_is_refused_by_default() {
  FakeStore store;
  const docv1::Document document = sample_document("guarded");
  const auto files = sample_bundle(document);
  targets::S3Config config;
  config.endpoint = store.endpoint();
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  config.bucket = "conversions";
  ::unsetenv("GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS");
  bool refused = false;
  try {
    targets::upload_bundle(config, files);
  } catch (const std::exception& error) {
    refused = std::string(error.what()).contains("non-public");
  }
  ::setenv("GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS", "1", 1);
  require(refused, "an upload to a loopback store is refused by default");
  require(store.received().empty(), "no request reached the loopback store");
}

}  // namespace targets_test

