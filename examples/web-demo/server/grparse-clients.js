// gRParse's own two services: the contracts staged and loaded, and a client for
// each.
"use strict";

const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const grpc = require("@grpc/grpc-js");
const protoLoader = require("@grpc/proto-loader");
const { TARGET, PROTO_ROOT, channelOptions, credentials } = require("./config");

function stageProtos() {
  const staged = fs.mkdtempSync(path.join(os.tmpdir(), "grparse-protos-"));
  const layout = [
    ["document.proto", "ai/pipestream/document/v1/document.proto"],
    ["parse_types.proto", "ai/pipestream/parse/v1/parse_types.proto"],
    ["parse.proto", "ai/pipestream/parse/v1/parse.proto"],
    ["parse_stream.proto", "ai/pipestream/parse/v1/parse_stream.proto"],
    // parse_types.proto imports the collector contracts whose typed rules it
    // carries (ebcdic_layout, lol_html_options, asr_options.remote).
    ["collectors/ebcdic.proto", "ai/pipestream/ebcdic/v1/ebcdic.proto"],
    ["collectors/lolhtml_types.proto", "lolhtml/v1/types.proto"],
    ["collectors/lolhtml_service.proto", "lolhtml/v1/lolhtml_service.proto"],
    ["collectors/asr_service.proto", "ai/pipestream/asr/v1/asr_service.proto"],
    // document.proto imports the OpenNLP analysis document (Document.analyses).
    ["collectors/opennlp_document.proto", "org/apache/opennlp/grpc/v1/opennlp_document.proto"],
    ["collectors/opennlp_annotations.proto", "org/apache/opennlp/grpc/v1/opennlp_annotations.proto"],
  ];
  for (const [source, destination] of layout) {
    const target = path.join(staged, destination);
    fs.mkdirSync(path.dirname(target), { recursive: true });
    fs.copyFileSync(path.join(PROTO_ROOT, source), target);
  }
  return staged;
}

const stagedDir = stageProtos();
const definition = protoLoader.loadSync(
  [
    path.join(stagedDir, "ai/pipestream/parse/v1/parse.proto"),
    path.join(stagedDir, "ai/pipestream/parse/v1/parse_stream.proto"),
  ],
  { includeDirs: [stagedDir], enums: String, longs: Number, defaults: true, oneofs: true },
);
const parseV1 = grpc.loadPackageDefinition(definition).ai.pipestream.parse.v1;
const parseClient = new parseV1.ParseService(TARGET, credentials, channelOptions);
const streamClient = new parseV1.ParseStreamingService(TARGET, credentials, channelOptions);

module.exports = { parseClient, streamClient };
