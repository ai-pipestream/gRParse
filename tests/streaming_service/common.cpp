// The one helper of common.h that is not in the header.

#include "common.h"

#include <google/protobuf/message.h>
#include <google/protobuf/util/message_differencer.h>

namespace streaming_service_test {

bool same_message(const google::protobuf::Message& a, const google::protobuf::Message& b) {
  return google::protobuf::util::MessageDifferencer::Equals(a, b);
}

}  // namespace streaming_service_test
