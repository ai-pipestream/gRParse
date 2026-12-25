// Linked into every test of an AddressSanitizer build (cmake/KnownLeaks.cmake).
//
// OpenSSL keeps some memory for the life of the process: the error-queue
// state its config load leaves on the thread that runs curl_global_init,
// which gRParse runs once and never undoes (curl_global_cleanup is not
// thread-safe while transfers run).
//
// This runs it before main, where LeakSanitizer is told not to look, so that
// every leak it reports is one of ours. Naming the call in a suppression file
// instead needs the full stack of every allocation (fast_unwind_on_malloc=0),
// because the library keeps no frame pointers, and that slows the tests
// several times over.
#include <curl/curl.h>
#include <sanitizer/lsan_interface.h>

#include <cstdlib>

namespace {

[[maybe_unused]] const bool made = [] {
  const __lsan::ScopedDisabler unwatched;
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) std::abort();
  return true;
}();

}  // namespace
