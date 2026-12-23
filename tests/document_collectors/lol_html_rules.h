#pragma once

// The rules the lol-html cases send.

#include "common.h"

#include <optional>

#include "lolhtml/v1/lolhtml_service.grpc.pb.h"

namespace document_collectors_test {

namespace lolv1 = lolhtml::v1;

// The rules every lol-html case sends, in the collector's typed form.
inline std::optional<lolv1::ExtractOptions> lol_html_options() {
  lolv1::ExtractOptions options;
  auto* links = options.add_rules();
  links->set_id("links");
  links->set_selector("a[href]");
  links->add_captures(lolv1::CAPTURE_TAG_NAME);
  links->add_captures(lolv1::CAPTURE_ATTRIBUTES);
  links->add_captures(lolv1::CAPTURE_TEXT);
  auto* headings = options.add_rules();
  headings->set_id("headings");
  headings->set_selector("h2");
  headings->add_captures(lolv1::CAPTURE_TEXT);
  return options;
}

}  // namespace document_collectors_test

