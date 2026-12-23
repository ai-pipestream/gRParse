// Demo-shell registry: DEMO_UIS entries of the form
//   name=grpc_addr@ui_addr
// comma-separated, e.g.
//   DEMO_UIS="lol-html=127.0.0.1:50057@127.0.0.1:8083,libreoffice=127.0.0.1:50053@127.0.0.1:8084"
// grpc_addr is where the service's info RPC is called; ui_addr is the HTTP
// frontend (started with UI_BASE=/ui/<name>) that /ui/<name>/* proxies to.
"use strict";

const http = require("node:http");
const path = require("node:path");
const { credentials } = require("./config");
const { unreachable } = require("./unreachable");
const { KNOWN_UIS, resolveServiceProto, loadServiceCtor } = require("../peers");

// The peer registry (which sibling repo owns each contract, and where its
// service proto and include root sit) lives in peers.js so the vendoring
// script reads the same list. DEMO_PROTO_DIR overrides the resolver: point
// it at a directory holding one file per registry name ("lol-html.proto",
// ...) and those are used instead of the repo paths.
const DEMO_PROTO_DIR = process.env.DEMO_PROTO_DIR || "";

function parseRegistry(raw) {
  const entries = [];
  for (const spec of (raw || "").split(",")) {
    const trimmed = spec.trim();
    if (!trimmed) continue;
    const match = /^([A-Za-z0-9][A-Za-z0-9_-]*)=([^@\s]+)@([^@\s]+)$/.exec(trimmed);
    if (!match) {
      console.warn(`DEMO_UIS: ignoring malformed entry ${JSON.stringify(trimmed)} (want name=grpc_addr@ui_addr)`);
      continue;
    }
    const [, name, grpcAddr, uiAddr] = match;
    if (entries.some((entry) => entry.name === name)) {
      console.warn(`DEMO_UIS: ignoring duplicate entry for ${JSON.stringify(name)}`);
      continue;
    }
    const uiUrl = /^https?:\/\//.test(uiAddr) ? uiAddr : `http://${uiAddr}`;
    entries.push({ name, grpcAddr, uiUrl: uiUrl.replace(/\/+$/, "") });
  }
  return entries;
}

const registry = parseRegistry(process.env.DEMO_UIS);

// Loads the info-RPC client for one registry entry. Resolved lazily on the
// first /api/uis call so a missing proto file for a service nobody queries
// never stops the demo from booting; failures are cached as unreachable.
const infoClients = new Map();

function infoClientFor(entry) {
  if (infoClients.has(entry.name)) return infoClients.get(entry.name);
  let client = null;
  try {
    const known = KNOWN_UIS[entry.name];
    if (!known) throw new Error(`no proto map entry for ${entry.name}; set DEMO_PROTO_DIR with ${entry.name}.proto`);
    const resolved = DEMO_PROTO_DIR
      ? { file: path.join(DEMO_PROTO_DIR, `${entry.name}.proto`), includeDirs: [DEMO_PROTO_DIR] }
      : resolveServiceProto(known);
    const ctor = loadServiceCtor(entry.name, resolved);
    client = { rpc: new ctor(entry.grpcAddr, credentials), method: known.method || "GetServiceInfo" };
  } catch (error) {
    console.warn(`DEMO_UIS: ${entry.name}: proto unavailable (${error.message})`);
    client = { error };
  }
  infoClients.set(entry.name, client);
  return client;
}

// One live info-RPC call per registry entry; 1.5s deadline so a dead
// service only ever costs the tab bar that long.
function fetchUi(entry) {
  const fallback = { name: entry.name, title: entry.name, path: `/ui/${entry.name}`, description: "", reachable: false };
  const loaded = infoClientFor(entry);
  if (loaded.error) return Promise.resolve(unreachable(fallback, `proto unavailable: ${loaded.error.message}`));
  return new Promise((resolve) => {
    let settled = false;
    const finish = (value) => { if (!settled) { settled = true; resolve(value); } };
    try {
      loaded.rpc[loaded.method]({}, { deadline: Date.now() + 1500 }, (error, response) => {
        if (error) { finish(unreachable(fallback, error)); return; }
        const ui = (response && response.ui) || {};
        finish({
          name: entry.name,
          title: ui.title || entry.name,
          path: ui.path || `/ui/${entry.name}`,
          description: ui.description || "",
          reachable: true,
        });
      });
    } catch (error) {
      finish(unreachable(fallback, error));
    }
    setTimeout(() => finish(unreachable(fallback)), 2000).unref();
  });
}

// Short cache so a tab bar refreshing every few seconds doesn't hammer the
// services with one gRPC call per tab per refresh.
let uisCache = null;
const UIS_CACHE_MS = 5000;

async function aggregatedUis() {
  if (uisCache && uisCache.expires > Date.now()) return uisCache.payload;
  const payload = await Promise.all(registry.map(fetchUi));
  uisCache = { expires: Date.now() + UIS_CACHE_MS, payload };
  return payload;
}

// Raw http.request piping: no body buffering, so NDJSON/SSE-style streams
// from the frontends flow through chunk by chunk, and large uploads stream
// up rather than landing in memory here first.
function proxyToFrontend(entry, request, response) {
  // originalUrl keeps the /ui/<name> prefix express strips from req.url at
  // the mount: the frontends serve under their UI_BASE, so the path goes
  // upstream unchanged.
  const upstream = http.request(`${entry.uiUrl}${request.originalUrl}`, {
    method: request.method,
    headers: { ...request.headers, host: new URL(entry.uiUrl).host },
  }, (upstreamResponse) => {
    response.writeHead(upstreamResponse.statusCode || 502, upstreamResponse.headers);
    upstreamResponse.pipe(response);
  });
  upstream.on("error", (error) => {
    if (response.headersSent) {
      response.destroy(error);
      return;
    }
    response.status(502).json({ error: `frontend for ${entry.name} unreachable: ${error.message}` });
  });
  request.pipe(upstream);
}

module.exports = { registry, aggregatedUis, proxyToFrontend };
