// What a hybrid request counts tokens with and how many it lets into a
// chunk. Internal seam of the chunking module (src/chunking/*).
//
// `tokenizer` is "wordish/1" (the default), "hf/1", or the name of a model on
// the Hugging Face Hub. A named model's tokenizer.json is read from the
// tokenizer directory (hf_tokenizer_dir), in the folder
// "<organization>--<model>", the way tools that keep several models in one
// directory name them, or in "<model>" when the name has no organization.
// Nothing is downloaded. hf/1 finds its tokenizer.json as token_counter.h
// describes.
//
// max_tokens may be left out when a model's tokenizer counts. It is then the
// longest input the model takes, less the special tokens the model puts
// around every input: its limit has those in it, a chunk's count does not.
// The limit is stated beside the tokenizer.json, as max_seq_length in
// sentence_bert_config.json or, when that states none, as the smaller of
// model_max_length in tokenizer_config.json and max_position_embeddings in
// config.json: a tokenizer may read more than its model has positions for.
// config.json alone is no statement, because some models keep a few of their
// positions to themselves. A file that is there and cannot be used is no
// reason to ask the next one, which may state more than the model takes.
// wordish/1 is no model's and has no limit to give.
#ifndef GRPARSE_CHUNKING_HYBRID_OPTIONS_H
#define GRPARSE_CHUNKING_HYBRID_OPTIONS_H

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "token_counter.h"

namespace grparse::chunking {

// Refuses the options no document can be chunked with, so that a request
// fails before it is parsed. This runs on the thread a call arrives on and
// looks only at what is quick to see: the tokenizer.json is there and holds a
// JSON object, and a model that has to give the budget states its limit. To
// tell whether the file is a tokenizer, and whether the limit leaves room for
// text, takes building the tokenizer, which is settle_hybrid_options's work.
// A refusal is an INVALID_ARGUMENT naming the option.
grpc::Status validate_hybrid_options(
    const ai::pipestream::parse::v1::HybridChunkerOptions& options);

// Builds the tokenizer the options name in `counter` and fills in the
// max_tokens they leave to its model. A large vocabulary takes a second and
// some hundred MiB, so this belongs in the worker that chunks. It refuses
// what validate_hybrid_options refuses, and a file the request names that
// turns out to be no tokenizer in the words for one that is missing. The
// server's own hf/1 file being none is INTERNAL: no request can do anything
// about that.
grpc::Status settle_hybrid_options(ai::pipestream::parse::v1::HybridChunkerOptions* options,
                                   TokenCounter* counter);

}  // namespace grparse::chunking

#endif
