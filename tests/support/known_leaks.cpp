// Linked into every test of an AddressSanitizer build (cmake/KnownLeaks.cmake).
//
// Two libraries keep memory for the life of the process, once and on their
// first use, and never free it:
//
//   ONNX Runtime  14 bytes inside OrtApis::CreateEnv, for the first
//                 Ort::Env a process builds; later ones do not.
//   OpenSSL       the error-queue state its config load leaves on the thread
//                 that runs curl_global_init, which gRParse runs once and
//                 never undoes (curl_global_cleanup is not thread-safe while
//                 transfers run).
//
// This makes both before main, where LeakSanitizer is told not to look, so
// that every leak it reports is one of ours. Naming them in a suppression
// file instead needs the full stack of every allocation
// (fast_unwind_on_malloc=0), because the calls to name lie outside libraries
// that keep no frame pointers, and that slows the tests up to a hundred times.
#include <curl/curl.h>
#include <onnxruntime_cxx_api.h>
#include <sanitizer/lsan_interface.h>

#include <cstdlib>

namespace {

[[maybe_unused]] const bool made = [] {
  const __lsan::ScopedDisabler unwatched;
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) std::abort();
  const Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "known-leaks");
  return true;
}();

}  // namespace
