// Where the services and the contracts are, and the limits every bridge shares:
// read once from the environment.
"use strict";

const path = require("node:path");
const grpc = require("@grpc/grpc-js");

const TARGET = process.env.GRPARSE_TARGET || "localhost:50051";
// The standalone fastwarc-grpc server (fastwarc.v1.WarcService) backing the
// native FastWARC tab; see fastwarc-bridge.js.
const FASTWARC_TARGET = process.env.FASTWARC_TARGET || "127.0.0.1:50060";
// The grpc-asr server (ai.pipestream.asr.v1.AsrService, whisper.cpp
// speech-to-text) backing the native ASR tab; see asr-bridge.js.
const ASR_TARGET = process.env.ASR_TARGET || "127.0.0.1:50055";
// The grpc-enrich server (ai.pipestream.enrich.v1.EnrichService, VLM item
// annotations) backing the native Enrich tab; see enrich-bridge.js.
const ENRICH_TARGET = process.env.ENRICH_TARGET || "127.0.0.1:50056";
// The grpc-vlm-convert server (ai.pipestream.vlm.v1.VlmConvertService, VLM
// page parse) backing the native VLM Convert tab; see
// vlm-convert-bridge.js.
const VLM_CONVERT_TARGET = process.env.VLM_CONVERT_TARGET || "127.0.0.1:50058";
const PORT = Number(process.env.PORT || 8080);
// Optional mount prefix (e.g. "/ui/grparse") for running behind a reverse
// proxy that forwards each service under its own path. Empty keeps the
// historical behavior of serving everything from the root.
const uiBaseRaw = process.env.UI_BASE || "";
const UI_BASE = uiBaseRaw === "" || uiBaseRaw === "/"
  ? ""
  : `/${uiBaseRaw.replace(/^\/+|\/+$/g, "")}`;
// The repo keeps the contract files at its root; their imports use the
// ai/pipestream/... layout, so stage copies into that shape before loading.
const PROTO_ROOT = process.env.GRPARSE_PROTO_DIR || path.resolve(__dirname, "..", "..", "..");
const CHUNK_BYTES = 1024 * 1024;
const MAX_UPLOAD = "500mb"; // matches the server's stream limit

const channelOptions = { "grpc.max_receive_message_length": 128 * 1024 * 1024 };
const credentials = grpc.credentials.createInsecure();

module.exports = {
  TARGET, FASTWARC_TARGET, ASR_TARGET, ENRICH_TARGET, VLM_CONVERT_TARGET, PORT, UI_BASE, PROTO_ROOT,
  CHUNK_BYTES, MAX_UPLOAD, channelOptions, credentials,
};
