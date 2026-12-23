// Headless-service bridges: grpc-asr (ai.pipestream.asr.v1.AsrService),
// grpc-enrich (ai.pipestream.enrich.v1.EnrichService), and grpc-vlm-convert
// (ai.pipestream.vlm.v1.VlmConvertService) are pipeline services with no
// web UI of their own, so the shell carries each as a native tab
// (public/asr.html, public/enrich.html, public/vlm-convert.html) backed by
// the /api/<name> endpoints of its own file. The pattern mirrors the FastWARC
// bridge: contracts resolve from the sibling repos through the same
// KNOWN_UIS/resolveServiceProto map, GetServiceInfo doubles as the health
// probe (1.5s deadline, 5s cache), and each conversion call relays the
// service's live event stream as NDJSON.
"use strict";

const { channelOptions, credentials } = require("./config");
const { unreachable } = require("./unreachable");
const { KNOWN_UIS, resolveServiceProto, loadServiceCtor } = require("../peers");

// Lazy client plus cached GetServiceInfo probe for one headless service.
// mapInfo reduces the info response to the status payload the page renders;
// probe failure reports unreachable instead of breaking the page.
function nativeBridge(name, target, mapInfo) {
  const state = { clients: null, status: null };
  const clients = () => {
    if (state.clients) return state.clients;
    try {
      const ctor = loadServiceCtor(name, resolveServiceProto(KNOWN_UIS[name]));
      state.clients = { rpc: new ctor(target, credentials, channelOptions) };
    } catch (error) {
      console.warn(`${name}: proto unavailable (${error.message})`);
      state.clients = { error };
    }
    return state.clients;
  };
  const probe = () => {
    const fallback = { reachable: false };
    const loaded = clients();
    if (loaded.error) return Promise.resolve(unreachable(fallback, `proto unavailable: ${loaded.error.message}`));
    return new Promise((resolve) => {
      let settled = false;
      const finish = (value) => { if (!settled) { settled = true; resolve(value); } };
      try {
        loaded.rpc.GetServiceInfo({}, { deadline: Date.now() + 1500 }, (error, info) => {
          if (error) { finish(unreachable(fallback, error)); return; }
          finish({ reachable: true, ...mapInfo(info) });
        });
      } catch (error) {
        finish(unreachable(fallback, error));
      }
      setTimeout(() => finish(unreachable(fallback)), 2000).unref();
    });
  };
  const status = async () => {
    if (state.status && state.status.expires > Date.now()) return state.status.payload;
    const payload = await probe();
    state.status = { expires: Date.now() + 5000, payload };
    return payload;
  };
  return { clients, status };
}

// Generic enum-prefix stripper for the page-facing labels.
function stripEnum(value, prefix) {
  return typeof value === "string" ? value.replace(prefix, "").toLowerCase() : "unknown";
}

// Generic text cap so no single NDJSON line carries a whole transcript or
// model response.
const NATIVE_PREVIEW_CHARS = 512;
function capChars(text, limit) {
  const value = String(text || "");
  return value.length > limit ? `${value.slice(0, limit)}…` : value;
}

module.exports = { nativeBridge, stripEnum, capChars, NATIVE_PREVIEW_CHARS };
