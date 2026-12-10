#pragma once

#include <string>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

// An INVALID_ARGUMENT that names the rejected option: the message for
// people, and a typed OptionRejection packed in google.rpc.Status.details
// (the status's error_details) for programs.
grpc::Status option_rejected(const std::string& option_path,
                             ai::pipestream::parse::v1::OptionRejectionReason reason,
                             const std::string& rejected_value_raw, const std::string& message);

// The refusal of a document whose detected InputFormat no collector reads
// (input_format_unparsed): an option_rejected at `option_path`, the request
// field that carried the bytes, with reason NOT_IMPLEMENTED and the format's
// enum name as the rejected value and in the message.
grpc::Status unparsed_input_rejected(const std::string& option_path,
                                     ai::pipestream::parse::v1::InputFormat format,
                                     const std::string& surface);

}  // namespace grparse
