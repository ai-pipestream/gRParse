// What a hybrid request counts tokens with and how many it lets into a
// chunk, settled before any parsing starts. Internal seam of the chunking
// module (src/chunking/*).
#ifndef GRPARSE_CHUNKING_HYBRID_OPTIONS_H
#define GRPARSE_CHUNKING_HYBRID_OPTIONS_H

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "token_counter.h"

namespace grparse::chunking {

// Checks `options` and fills in the max_tokens they leave to a model.
//
// `tokenizer` is "wordish/1" (the default), "hf/1", or the name of a model on
// the Hugging Face Hub. A named model's tokenizer.json is read from the
// tokenizer directory (hf_tokenizer_dir), in the folder
// "<organization>--<model>", the way tools that keep several models in one
// directory name them. Nothing is downloaded. hf/1 finds its tokenizer.json
// as token_counter.h describes.
//
// max_tokens may be left out when a model's tokenizer counts. It is then the
// longest input the model takes, less the special tokens the model puts
// around every input: its limit has those in it, a chunk's count does not.
// The limit is stated beside the tokenizer.json, as max_seq_length in
// sentence_bert_config.json or else as model_max_length in
// tokenizer_config.json. wordish/1 is no model's and has no limit to give.
//
// Anything else is an INVALID_ARGUMENT naming the option. `counter`, unless
// null, is left counting with the tokenizer the options name.
grpc::Status settle_hybrid_options(ai::pipestream::parse::v1::HybridChunkerOptions* options,
                                   TokenCounter* counter = nullptr);

// What settle_hybrid_options says of `options`, so that a request that cannot
// be chunked fails before it is parsed.
grpc::Status validate_hybrid_options(
    const ai::pipestream::parse::v1::HybridChunkerOptions& options);

}  // namespace grparse::chunking

#endif
