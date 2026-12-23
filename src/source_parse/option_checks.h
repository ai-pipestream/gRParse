#pragma once

// The groups of checks validate_options (source_parse.h) runs over a
// request's options, one function per group of fields. `surface` names the
// RPC in every rejection.

#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/document_parser_service.h"

namespace grparse {

// Nested picture-description engines map onto enrich fields this binary can
// forward (repo_id / url / timeout / concurrency / classification_*, and the
// api's prompt, params and headers in the enrich service's typed form).
// Local and API are mutually exclusive. The local engine's prompt and
// generation_config are accepted for Docling clients (ScalarValue maps) even
// though the enrich dial does not forward them; the response names both as
// not forwarded (option_notices).
grpc::Status validate_picture_description_engines(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// A request that names its own remote model endpoint has a peer call that
// address on the caller's behalf, so it is refused unless the operator set
// GRPARSE_ENABLE_REMOTE_SERVICES=on (docling-serve's
// DOCLING_SERVE_ENABLE_REMOTE_SERVICES). A vlm_pipeline_model_api.url that
// is not an http(s) URL is a preset name, never dialed, and stays allowed.
grpc::Status validate_remote_services(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options,
    const CollectorEndpoints* collectors, const std::string& surface);

// VLM selection fields are accepted so Docling clients that always set them
// are not turned away. They are mutually exclusive (preset / enum / local /
// api). PROCESSING_PIPELINE_VLM uses them when the convert peer is configured.
grpc::Status validate_vlm_selection(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// Custom-config fields mirror Docling: typed VLM option messages plus open
// ScalarValue maps for dict[str, Any]. Known keys are soft-validated; empty
// maps are a no-op.
grpc::Status validate_custom_configs(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// The heading pass's two switches must agree when both are given, and the
// numeric tunables must be in range; the rest of the message is accepted as
// documented on HeadingHierarchyOptions.
grpc::Status validate_heading_options(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

}  // namespace grparse
