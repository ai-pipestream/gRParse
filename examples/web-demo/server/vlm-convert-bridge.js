// The VLM Convert tab's bridge: page images in, converted pages out as they
// finish.
"use strict";

const express = require("express");
const { VLM_CONVERT_TARGET, MAX_UPLOAD } = require("./config");
const { nativeBridge, stripEnum, capChars, NATIVE_PREVIEW_CHARS } = require("./native-bridge");
const { mapText } = require("./page-events");

const routes = express.Router();

const vlmConvertBridge = nativeBridge("vlm-convert", VLM_CONVERT_TARGET, (info) => ({
  version: info.version,
  endpoint: info.endpoint || "",
  vlmConfigured: Boolean(info.endpoint),
  presets: (info.presets || []).map((value) => stripEnum(value, "VLM_PRESET_")),
  rawPresets: info.rawPresets || [],
  concurrency: info.concurrency,
  maxPageBytes: info.maxPageBytes,
  maxPages: info.maxPages,
}));

// A converted page's Document fragment reduced to the summary the VLM
// Convert page renders: item counts plus a capped per-item preview. mapText
// reads the same canonical document shape, so it is reused here.
function mapVlmPageDocument(pageDocument) {
  const doc = pageDocument.document || {};
  const texts = (doc.texts || []).map(mapText).filter(Boolean);
  return {
    type: "page",
    pageNo: pageDocument.pageNo,
    texts: texts.length,
    tables: (doc.tables || []).length,
    pictures: (doc.pictures || []).length,
    items: texts.slice(0, 200).map((item) => ({
      label: item.label,
      text: capChars(item.text, NATIVE_PREVIEW_CHARS),
    })),
  };
}

// Status badge for the native VLM Convert tab; cached like the other
// probes. The payload's vlmConfigured/endpoint fields let the page say
// "reachable but no VLM endpoint configured" instead of a generic failure.
routes.get("/api/vlm-convert/status", (_request, response) => {
  vlmConvertBridge.status().then(
    (status) => response.json(status),
    () => response.json({ reachable: false }),
  );
});

// JSON in ({ preset, presetRaw, responseFormat, prompt, endpoint, pages:
// [{ pageNo, png: base64, width, height }] }), one NDJSON line per
// conversion event out: started lines as pages enter the model queue, a
// page line per converted Document fragment (in completion order, keyed by
// pageNo), raw lines for mapping failures or endpoint errors, a complete
// line from the trailer, grpc-error on failure, done last. A missing VLM
// endpoint surfaces as the service's FAILED_PRECONDITION grpc-error.
routes.post(
  "/api/vlm-convert/convert",
  express.json({ limit: MAX_UPLOAD }),
  (request, response) => {
    const clients = vlmConvertBridge.clients();
    if (clients.error) {
      response.status(502).json({ error: `vlm-convert proto unavailable: ${clients.error.message}` });
      return;
    }
    const body = request.body || {};
    const pages = Array.isArray(body.pages) ? body.pages : [];
    if (pages.length === 0 || pages.some((page) => typeof page.png !== "string" || !page.png)) {
      response.status(400).json({ error: "pages must be a non-empty array of { pageNo, png (base64) }" });
      return;
    }

    response.setHeader("Content-Type", "application/x-ndjson");
    response.setHeader("Cache-Control", "no-store");

    const startedAt = Date.now();
    let pagesOut = 0;
    let finished = false;
    const send = (value) => response.write(`${JSON.stringify(value)}\n`);
    const finish = () => {
      if (finished) return;
      finished = true;
      send({ type: "done", pages: pagesOut, elapsedMs: Date.now() - startedAt });
      response.end();
    };

    const deadline = Date.now() + 10 * 60 * 1000;
    const call = clients.rpc.ConvertPages({ deadline });

    call.on("data", (event) => {
      if (event.pageStarted) {
        send({ type: "started", pageNo: event.pageStarted.pageNo });
      } else if (event.pageDocument) {
        pagesOut += 1;
        send(mapVlmPageDocument(event.pageDocument));
      } else if (event.pageRaw) {
        const raw = event.pageRaw;
        send({
          type: "raw",
          pageNo: raw.pageNo,
          text: capChars(raw.text, 2048) || undefined,
          error: raw.error || undefined,
        });
      } else if (event.complete) {
        const complete = event.complete;
        send({
          type: "complete",
          pagesStarted: complete.pagesStarted,
          pagesOk: complete.pagesOk,
          pagesFailed: complete.pagesFailed,
        });
      }
    });
    call.on("end", finish);
    call.on("error", (error) => {
      send({ type: "grpc-error", code: error.code, message: error.message });
      finish();
    });
    response.on("close", () => call.cancel());

    // Enum names pass through only when well-formed; anything else falls
    // back to the preset's default (UNSPECIFIED).
    const enumOrDefault = (value, prefix, fallback) =>
      (typeof value === "string" && value.startsWith(prefix) && /^[A-Z0-9_]+$/.test(value) ? value : fallback);
    call.write({
      options: {
        preset: enumOrDefault(body.preset, "VLM_PRESET_", "VLM_PRESET_UNSPECIFIED"),
        presetRaw: String(body.presetRaw || ""),
        responseFormat: enumOrDefault(body.responseFormat, "RESPONSE_FORMAT_", "RESPONSE_FORMAT_UNSPECIFIED"),
        prompt: String(body.prompt || ""),
        endpoint: String(body.endpoint || ""),
      },
    });
    for (const page of pages) {
      call.write({
        pageImage: {
          png: Buffer.from(page.png, "base64"),
          pageNo: Number(page.pageNo) || 0,
          width: Number(page.width) || 0,
          height: Number(page.height) || 0,
        },
      });
    }
    call.end();
  },
);

module.exports = routes;
