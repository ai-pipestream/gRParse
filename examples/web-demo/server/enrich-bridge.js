// The Enrich tab's bridge: pasted code, a formula or an image in, annotations
// out.
"use strict";

const express = require("express");
const { ENRICH_TARGET, MAX_UPLOAD } = require("./config");
const { nativeBridge, stripEnum, capChars } = require("./native-bridge");

const routes = express.Router();

// grpc-enrich and grpc-vlm-convert both depend on an external VLM server.
// Their status payloads carry vlmConfigured so the page and the shell tab
// can surface "reachable but no VLM endpoint configured" distinctly:
// without an endpoint every enrichment skips (SKIP_REASON_VLM_ERROR) and
// every conversion fails FAILED_PRECONDITION unless the request overrides.
const enrichBridge = nativeBridge("enrich", ENRICH_TARGET, (info) => ({
  serviceVersion: info.serviceVersion,
  apiVersion: info.apiVersion,
  defaultVlmEndpoint: info.defaultVlmEndpoint || "",
  vlmConfigured: Boolean(info.defaultVlmEndpoint),
  maxDocumentBytes: info.maxDocumentBytes,
  maxConcurrentVlmCalls: info.maxConcurrentVlmCalls,
}));

// One enrichment annotation reduced to the line the Enrich page renders,
// keyed by the item's self_ref. The annotation oneof identifies the job.
function mapEnrichAnnotation(annotation) {
  const base = { type: "annotation", selfRef: annotation.selfRef, model: annotation.model || undefined };
  const kind = annotation.annotation;
  if (kind === "description") {
    const description = annotation.description;
    return { ...base, kind: "description", text: description.text, confidence: description.confidence };
  }
  if (kind === "chartTable") {
    const chart = annotation.chartTable;
    const data = chart.table || {};
    return {
      ...base,
      kind: "chart",
      title: chart.title || undefined,
      rows: data.numRows || 0,
      cols: data.numCols || 0,
      csv: capChars(chart.csv, 2048),
    };
  }
  if (kind === "code") {
    const code = annotation.code;
    return {
      ...base,
      kind: "code",
      text: capChars(code.text, 2048),
      language: stripEnum(code.language, "CODE_LANGUAGE_LABEL_"),
      languageRaw: code.languageRaw || undefined,
    };
  }
  if (kind === "formula") {
    return { ...base, kind: "formula", text: capChars(annotation.formula.text, 2048) };
  }
  return { ...base, kind: "other" };
}

// Status badge for the native Enrich tab; cached like the other probes.
routes.get("/api/enrich/status", (_request, response) => {
  enrichBridge.status().then(
    (status) => response.json(status),
    () => response.json({ reachable: false }),
  );
});

// JSON in ({ code, formula, image: {base64, mime}, describe, chart,
// vlmEndpoint }), one NDJSON line per enrichment event out. The bridge maps
// the form fields into a minimal ai.pipestream.document.v1.Document —
// pasted code as a CodeItem, a pasted formula as a FormulaItem, an uploaded
// image as a PictureItem with an inline data-URI ImageRef (labelled CHART
// when chart extraction is requested, which is how the service selects
// pictures for that job) — and streams EnrichDocument with the document
// inline in the options message.
routes.post(
  "/api/enrich/annotate",
  express.json({ limit: MAX_UPLOAD }),
  (request, response) => {
    const clients = enrichBridge.clients();
    if (clients.error) {
      response.status(502).json({ error: `enrich proto unavailable: ${clients.error.message}` });
      return;
    }
    const body = request.body || {};
    const code = typeof body.code === "string" ? body.code.trim() : "";
    const formula = typeof body.formula === "string" ? body.formula.trim() : "";
    const image = body.image && typeof body.image.base64 === "string" && body.image.base64
      ? { base64: body.image.base64, mime: String(body.image.mime || "image/png") }
      : null;
    const describe = Boolean(body.describe) && Boolean(image);
    const chart = Boolean(body.chart) && Boolean(image);
    if (!code && !formula && !describe && !chart) {
      response.status(400).json({ error: "nothing to enrich: paste code or a formula, or upload an image" });
      return;
    }

    const document = { name: "web-demo" };
    const texts = [];
    if (code) {
      texts.push({
        code: {
          selfRef: `#/texts/${texts.length}`,
          label: "DOC_ITEM_LABEL_CODE",
          orig: code,
          text: code,
        },
      });
    }
    if (formula) {
      texts.push({
        formula: {
          base: {
            selfRef: `#/texts/${texts.length}`,
            label: "DOC_ITEM_LABEL_FORMULA",
            orig: formula,
            text: formula,
          },
        },
      });
    }
    if (texts.length > 0) document.texts = texts;
    if (image) {
      document.pictures = [{
        selfRef: "#/pictures/0",
        label: chart ? "DOC_ITEM_LABEL_CHART" : "DOC_ITEM_LABEL_PICTURE",
        image: {
          mimetype: image.mime,
          uri: `data:${image.mime};base64,${image.base64}`,
        },
      }];
    }

    response.setHeader("Content-Type", "application/x-ndjson");
    response.setHeader("Cache-Control", "no-store");

    const startedAt = Date.now();
    let annotations = 0;
    let finished = false;
    const send = (value) => response.write(`${JSON.stringify(value)}\n`);
    const finish = () => {
      if (finished) return;
      finished = true;
      send({ type: "done", annotations, elapsedMs: Date.now() - startedAt });
      response.end();
    };

    const deadline = Date.now() + 10 * 60 * 1000;
    const call = clients.rpc.EnrichDocument({ deadline });

    call.on("data", (event) => {
      if (event.started) {
        const started = event.started;
        send({
          type: "started",
          pictureDescriptions: started.pictureDescriptions,
          chartExtractions: started.chartExtractions,
          codeEnrichments: started.codeEnrichments,
          formulaEnrichments: started.formulaEnrichments,
        });
      } else if (event.annotation) {
        annotations += 1;
        send(mapEnrichAnnotation(event.annotation));
      } else if (event.skipped) {
        const skipped = event.skipped;
        send({
          type: "skipped",
          selfRef: skipped.selfRef,
          reason: stripEnum(skipped.reason, "SKIP_REASON_"),
          detail: skipped.detail || undefined,
        });
      } else if (event.complete) {
        const complete = event.complete;
        send({
          type: "complete",
          succeeded: complete.succeeded,
          skipped: complete.skipped,
          failed: complete.failed,
        });
      }
    });
    call.on("end", finish);
    call.on("error", (error) => {
      send({ type: "grpc-error", code: error.code, message: error.message });
      finish();
    });
    response.on("close", () => call.cancel());

    call.write({
      options: {
        doPictureDescription: describe,
        doChartExtraction: chart,
        doCodeEnrichment: Boolean(code),
        doFormulaEnrichment: Boolean(formula),
        vlmEndpoint: String(body.vlmEndpoint || ""),
        document,
      },
    });
    call.end();
  },
);

module.exports = routes;
