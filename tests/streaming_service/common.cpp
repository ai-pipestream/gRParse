// What the header does not define: the sanitizer build turns three checks off
// in a file that includes message_differencer.h itself (see CMakeLists.txt),
// so that header is included here and in no header.

#include "common.h"

#include <google/protobuf/message.h>
#include <google/protobuf/util/message_differencer.h>

namespace streaming_service_test {

bool same_message(const google::protobuf::Message& a, const google::protobuf::Message& b) {
  return google::protobuf::util::MessageDifferencer::Equals(a, b);
}

}  // namespace streaming_service_test
