// The ASR tab's bridge: media in, transcript segments out as they are decoded.
"use strict";

const express = require("express");
const { ASR_TARGET, MAX_UPLOAD } = require("./config");
const { nativeBridge } = require("./native-bridge");

const routes = express.Router();

const ASR_CHUNK_BYTES = 1024 * 1024;

const asrBridge = nativeBridge("asr", ASR_TARGET, (info) => ({
  version: info.version,
  whisperVersion: info.whisperVersion,
  backend: info.backend,
  models: info.models || [],
  maxMediaBytes: info.maxMediaBytes,
  maxDurationMs: info.maxDurationMs,
}));

// One transcript segment reduced to the line the ASR page renders.
function mapAsrSegment(segment) {
  return {
    index: segment.index,
    startMs: Number(segment.startMs) || 0,
    endMs: Number(segment.endMs) || 0,
    text: segment.text,
    avgLogprob: segment.avgLogprob,
    words: (segment.words || []).length,
  };
}

// Status badge for the native ASR tab; cached like the other probes.
routes.get("/api/asr/status", (_request, response) => {
  asrBridge.status().then(
    (status) => response.json(status),
    () => response.json({ reachable: false }),
  );
});

// Raw media bytes in (same 500 MiB cap as /api/parse), one NDJSON line per
// transcription event out: a media line from MediaInfo, partial/final lines
// as the decoder commits segments (finals replace partials by index), a
// complete line from the trailer, grpc-error on failure, done last. The
// page sends the model/language/task options as query params.
routes.post(
  "/api/asr/transcribe",
  express.raw({ type: () => true, limit: MAX_UPLOAD }),
  (request, response) => {
    const body = request.body;
    if (!Buffer.isBuffer(body) || body.length === 0) {
      response.status(400).json({ error: "empty upload" });
      return;
    }
    const clients = asrBridge.clients();
    if (clients.error) {
      response.status(502).json({ error: `asr proto unavailable: ${clients.error.message}` });
      return;
    }

    response.setHeader("Content-Type", "application/x-ndjson");
    response.setHeader("Cache-Control", "no-store");

    const startedAt = Date.now();
    let finals = 0;
    let finished = false;
    const send = (value) => response.write(`${JSON.stringify(value)}\n`);
    const finish = () => {
      if (finished) return;
      finished = true;
      send({ type: "done", segments: finals, elapsedMs: Date.now() - startedAt });
      response.end();
    };

    const deadline = Date.now() + 10 * 60 * 1000;
    const call = clients.rpc.Transcribe({ deadline });

    call.on("data", (event) => {
      if (event.mediaInfo) {
        const media = event.mediaInfo;
        send({
          type: "media",
          durationMs: Number(media.durationMs) || 0,
          audioCodec: media.audioCodec,
          sampleRateHz: media.sampleRateHz,
          channels: media.channels,
          hasVideo: Boolean(media.hasVideo),
          videoCodec: media.videoCodec || undefined,
        });
      } else if (event.partialSegment) {
        send({ type: "partial", ...mapAsrSegment(event.partialSegment) });
      } else if (event.finalSegment) {
        finals += 1;
        send({ type: "final", ...mapAsrSegment(event.finalSegment) });
      } else if (event.keyframe) {
        // Keyframes are not requested by the page; report them compactly if
        // a future option turns them on, never the PNG bytes.
        send({ type: "keyframe", timestampMs: Number(event.keyframe.timestampMs) || 0 });
      } else if (event.complete) {
        const complete = event.complete;
        send({
          type: "complete",
          language: complete.language,
          durationMs: Number(complete.durationMs) || 0,
          segmentCount: complete.segmentCount,
          tokenCount: Number(complete.tokenCount) || 0,
          keyframeCount: complete.keyframeCount,
        });
      }
    });
    call.on("end", finish);
    call.on("error", (error) => {
      send({ type: "grpc-error", code: error.code, message: error.message });
      finish();
    });
    response.on("close", () => call.cancel());

    // Options ride the first message alone, then the encoded media in file
    // order, then half-close.
    call.write({
      options: {
        model: String(request.query.model || ""),
        language: String(request.query.language || ""),
        task: request.query.task === "translate" ? "TASK_TRANSLATE" : "TASK_TRANSCRIBE",
        wordTimestamps: request.query.word_timestamps === "true",
      },
    });
    for (let offset = 0; offset < body.length; offset += ASR_CHUNK_BYTES) {
      call.write({ chunk: { data: body.subarray(offset, offset + ASR_CHUNK_BYTES) } });
    }
    call.end();
  },
);

module.exports = routes;
