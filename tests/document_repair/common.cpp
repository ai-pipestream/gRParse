// What the header does not define: the sanitizer build turns three checks off
// in a file that includes message_differencer.h itself (see CMakeLists.txt),
// so that header is included here and in no header.

#include "common.h"

#include <google/protobuf/util/message_differencer.h>

namespace document_repair_test {

bool same(const docv1::Document& left, const docv1::Document& right) {
  return google::protobuf::util::MessageDifferencer::Equals(left, right);
}

}  // namespace document_repair_test

