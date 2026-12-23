// Web demo for gRParse: accepts a document upload, feeds it to
// ParseStreamingService/StreamProcessDocument in chunks, and relays each
// page event to the browser as one NDJSON line the moment it arrives.
// The browser never sees gRPC; this process is the bridge.
//
// With DEMO_UIS set the same process doubles as the demo shell for the
// whole grpc-services family: the header grows a tab bar fed by
// GET /api/uis (each tab's title/description/readiness read live from the
// service's gRPC info RPC), and /ui/<name>/* is reverse-proxied to that
// service's own web frontend so each tab renders in an iframe below.
//
// server/ holds the parts: the configuration, the shell's registry and
// proxy, and one bridge for each service behind the page.
"use strict";

const fs = require("node:fs");
const path = require("node:path");
const express = require("express");
const { TARGET, PORT, UI_BASE } = require("./server/config");
// Stages and loads gRParse's own contracts.
const { parseClient } = require("./server/grparse-clients");
const peers = require("./peers");

const { registry, aggregatedUis, proxyToFrontend } = require("./server/shell");

const app = express();
// Everything the page talks to lives on one router, mounted at UI_BASE when
// set so the whole surface (assets, API, sample) moves under the prefix.
const surface = express.Router();

// Shell mode is mutually exclusive with UI_BASE: the shell owns the root
// (and /ui/* for its proxies); as one tab inside another shell, this app is
// a plain frontend serving under its prefix.
const shellMode = registry.length > 0 && !UI_BASE;

// Meta/script additions the entry page needs: ui-base when mounted under a
// prefix (so app.js prefixes its fetches), shell mode's meta flag plus the
// shell.js tag when the tab bar should render. With neither set the page
// ships byte-identical to the static file.
function serveIndex(_request, response) {
  if (!UI_BASE && !shellMode) {
    response.sendFile(path.join(__dirname, "public", "index.html"));
    return;
  }
  const indexHtml = fs.readFileSync(path.join(__dirname, "public", "index.html"), "utf8");
  const tags = [];
  if (UI_BASE) tags.push(`<meta name="ui-base" content="${UI_BASE}" />`);
  if (shellMode) tags.push('<meta name="shell" content="on" />');
  let injected = indexHtml.replace(
    '<meta name="viewport" content="width=device-width, initial-scale=1" />',
    `<meta name="viewport" content="width=device-width, initial-scale=1" />\n  ${tags.join("\n  ")}`,
  );
  if (shellMode) {
    injected = injected.replace(
      '<script src="app.js"></script>',
      '<script src="shell.js"></script>\n  <script src="app.js"></script>',
    );
  }
  response.type("html").send(injected);
}

if (UI_BASE) {
  surface.get("/", serveIndex);
  surface.get("/index.html", serveIndex);
  // Relative asset URLs only resolve under the base with a trailing slash.
  // Express matches this route loosely, so guard on the exact path to keep
  // "$UI_BASE/" itself from redirecting to itself.
  app.get(UI_BASE, (request, response, next) => {
    if (request.path !== UI_BASE) {
      next();
      return;
    }
    response.redirect(`${UI_BASE}/`);
  });
} else if (shellMode) {
  surface.get("/", serveIndex);
  surface.get("/index.html", serveIndex);
}

surface.use(express.static(path.join(__dirname, "public")));

surface.get("/api/health", (_request, response) => {
  parseClient.Health({}, { deadline: Date.now() + 5000 }, (error, health) => {
    if (error) {
      response.status(502).json({ ok: false, target: TARGET, error: error.message });
      return;
    }
    response.json({ ok: true, target: TARGET, status: health.status, version: health.version });
  });
});

if (shellMode) {
  // Tab data for the shell header: one entry per registered service, with
  // the UiInfo block read live off the service's gRPC info RPC.
  surface.get("/api/uis", (_request, response) => {
    aggregatedUis().then(
      (uis) => response.json({ uis }),
      (error) => response.status(500).json({ error: error.message }),
    );
  });

  // Each registered frontend is proxied under its shell path; the FEs are
  // started with UI_BASE=/ui/<name>, so the path forwards unchanged.
  for (const entry of registry) {
    app.use(`/ui/${entry.name}`, (request, response) => proxyToFrontend(entry, request, response));
  }
}

surface.use(require("./server/parse-bridge"));
surface.use(require("./server/document-bridge"));
surface.use(require("./server/fastwarc-bridge"));
surface.use(require("./server/asr-bridge"));
surface.use(require("./server/enrich-bridge"));
surface.use(require("./server/vlm-convert-bridge"));

app.use(UI_BASE || "/", surface);

// `node server.js --check-protos` loads the four gRParse contracts (already
// staged above) and every peer contract in KNOWN_UIS without dialing
// anything, then exits nonzero naming the failures. The Dockerfile runs it
// as a build gate so an image that would answer "proto unavailable" for a
// tab never ships. It comes last, so an image that lacks one of the server's
// files fails there too.
if (process.argv.includes("--check-protos")) {
  process.exit(peers.reportCheck(peers.checkProtos()));
}

const listening = app.listen(PORT, (error) => {
  if (error) throw error;
  const base = UI_BASE ? `${UI_BASE}/` : "/";
  console.log(`gRParse web demo on http://localhost:${listening.address().port}${base} -> ${TARGET}`);
  if (shellMode) {
    console.log(`demo shell tabs: ${registry.map((entry) => `${entry.name} (${entry.grpcAddr} -> ${entry.uiUrl})`).join(", ")}`);
  }
});
