// The whole bridge as a process, against a stand-in service: what a browser
// gets when the service behind a tab fails.
"use strict";

const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const { once } = require("node:events");
const fs = require("node:fs/promises");
const net = require("node:net");
const os = require("node:os");
const path = require("node:path");
const readline = require("node:readline");
const { test } = require("node:test");
const grpc = require("@grpc/grpc-js");

const peers = require("../peers");

// Starts the server on a free port and returns its address once it listens.
async function startBridge(t, env) {
  const scratch = await fs.mkdtemp(path.join(os.tmpdir(), "web-demo-test-"));
  const bridge = spawn(process.execPath, ["server.js"], {
    cwd: path.resolve(__dirname, ".."),
    // Nothing of the caller's: a proxy or UI_BASE there would change the answers.
    env: { PATH: process.env.PATH, TMPDIR: scratch, PORT: "0", ...env },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let errors = "";
  bridge.stderr.setEncoding("utf8").on("data", (text) => { errors += text; });
  const gone = once(bridge, "close");
  t.after(async () => {
    bridge.kill();
    await gone;
    await fs.rm(scratch, { recursive: true });
  });
  for await (const line of readline.createInterface({ input: bridge.stdout })) {
    const [before, after] = line.split("gRParse web demo on ");
    if (before === "" && after) {
      t.after(() => { if (errors) t.diagnostic(errors); });
      return after.split(" ")[0];
    }
  }
  const [code] = await gone;
  throw new Error(`the server ended with ${code} before it listened: ${errors}`);
}

async function postWarc(base) {
  const response = await fetch(`${base}api/fastwarc/parse`, { method: "POST", body: "not an archive" });
  assert.equal(response.status, 200);
  return (await response.text()).trimEnd().split("\n").map((line) => JSON.parse(line));
}

// Starts a WARC service that answers with parseWarc and returns its target.
async function startWarcService(t, parseWarc) {
  const { fastwarc } = peers.KNOWN_UIS;
  const { service } = peers.loadServiceCtor("fastwarc", peers.resolveServiceProto(fastwarc, [peers.PEER_PROTOS_DIR]));
  const server = new grpc.Server();
  server.addService(service, { ParseWarc: parseWarc });
  const port = await new Promise((resolve, reject) => {
    server.bindAsync("127.0.0.1:0", grpc.ServerCredentials.createInsecure(), (error, bound) => (error ? reject(error) : resolve(bound)));
  });
  t.after(() => server.forceShutdown());
  return `127.0.0.1:${port}`;
}

test("a WARC parse the service refuses is reported once and the bridge keeps serving", { timeout: 60_000 }, async (t) => {
  const target = await startWarcService(t, (call) => {
    call.on("data", () => {});
    call.on("end", () => call.emit("error", { code: grpc.status.INVALID_ARGUMENT, details: "no WARC header" }));
  });
  const base = await startBridge(t, { FASTWARC_TARGET: target });

  const lines = await postWarc(base);
  assert.deepEqual(lines.map((line) => line.type), ["error", "done"]);
  assert.ok(lines[0].message.includes("no WARC header"), lines[0].message);
  assert.equal((await fetch(`${base}index.html`)).status, 200, "the bridge still answers");
});

test("a WARC record with a date no calendar has is relayed without it and the bridge keeps serving", { timeout: 60_000 }, async (t) => {
  // The last second a Date holds on either side, the first one past it, and
  // the far end of the field.
  const last = 8.64e12;
  const dates = [1735084800, last, last + 1, -last, -last - 1, "9223372036854775807", undefined];
  const target = await startWarcService(t, (call) => {
    call.on("data", () => {});
    call.on("end", () => {
      dates.forEach((seconds, index) => {
        const recordDate = seconds === undefined ? undefined : { seconds };
        call.write({ recordStart: { metadata: { recordId: `<urn:${index}>`, streamPos: index * 10, recordDate } } });
        call.write({ payloadChunk: { data: Buffer.from(`text ${index}`) } });
        call.write({ recordEnd: { payloadLength: 6 } });
      });
      call.end();
    });
  });
  const base = await startBridge(t, { FASTWARC_TARGET: target });

  const lines = await postWarc(base);
  assert.deepEqual(lines.filter((line) => line.type === "start").map((line) => line.recordDate), [
    "2024-12-25T00:00:00.000Z", "+275760-09-13T00:00:00.000Z", undefined, "-271821-04-20T00:00:00.000Z", undefined, undefined, undefined,
  ]);
  // The page hangs a preview and a length on the row it added last, so a bad
  // date is reported before its record.
  const record = ["start", "preview", "end"];
  const reported = ["error", ...record];
  assert.deepEqual(lines.map((line) => line.type), [
    ...record, ...record, ...reported, ...record, ...reported, ...reported, ...record, "done",
  ]);
  assert.deepEqual(lines.filter((line) => line.type === "error").map((line) => [line.streamPos, line.recoverable, line.message]), [
    [20, true, "the record's date is out of range: 8640000000001 seconds from 1970"],
    [40, true, "the record's date is out of range: -8640000000001 seconds from 1970"],
    [50, true, "the record's date is out of range: 9223372036854776000 seconds from 1970"],
  ]);
  assert.equal(lines.at(-1).records, dates.length);
  assert.equal((await fetch(`${base}index.html`)).status, 200, "the bridge still answers");
});

test("a WARC parse with the service down is reported once and the bridge keeps serving", { timeout: 60_000 }, async (t) => {
  const base = await startBridge(t, { FASTWARC_TARGET: "127.0.0.1:1" });
  const lines = await postWarc(base);
  assert.deepEqual(lines.map((line) => line.type), ["error", "done"]);
  assert.equal((await fetch(`${base}index.html`)).status, 200, "the bridge still answers");
});

test("a taken port is an error, not a server that says it runs", { timeout: 60_000 }, async (t) => {
  const other = net.createServer().listen(0);
  await once(other, "listening");
  t.after(() => other.close());
  await assert.rejects(startBridge(t, { PORT: String(other.address().port) }), ({ message }) => {
    assert.ok(message.startsWith("the server ended with 1 before it listened: "), message);
    assert.ok(message.includes("EADDRINUSE"), message);
    return true;
  });
});

test("the image's check fails for every file of the server that is missing", { timeout: 120_000 }, async (t) => {
  const demo = path.resolve(__dirname, "..");
  const copy = await fs.mkdtemp(path.join(os.tmpdir(), "web-demo-image-"));
  t.after(() => fs.rm(copy, { recursive: true }));
  const files = ["peers.js", "image-ref.js", ...(await fs.readdir(path.join(demo, "server"))).map((name) => path.join("server", name))];
  for (const name of ["server.js", "peer-protos", ...files]) await fs.cp(path.join(demo, name), path.join(copy, name), { recursive: true });
  await fs.symlink(path.join(demo, "node_modules"), path.join(copy, "node_modules"));
  const env = { PATH: process.env.PATH, TMPDIR: copy, GRPARSE_PROTO_DIR: path.resolve(demo, "..", "..") };
  const check = async () => {
    const run = spawn(process.execPath, ["server.js", "--check-protos"], { cwd: copy, env, stdio: ["ignore", "ignore", "pipe"], timeout: 30_000 });
    let errors = "";
    run.stderr.setEncoding("utf8").on("data", (text) => { errors += text; });
    const [code] = await once(run, "close");
    return { code, errors };
  };
  const whole = await check();
  assert.equal(whole.code, 0, whole.errors);
  for (const name of files) {
    await fs.rename(path.join(copy, name), path.join(copy, "missing"));
    const { code, errors } = await check();
    assert.equal(code, 1, `without ${name}: ${errors}`);
    assert.ok(errors.includes("Cannot find module"), `without ${name}: ${errors}`);
    await fs.rename(path.join(copy, "missing"), path.join(copy, name));
  }
});
