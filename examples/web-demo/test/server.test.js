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

test("a WARC parse the service refuses is reported once and the bridge keeps serving", { timeout: 60_000 }, async (t) => {
  const { fastwarc } = peers.KNOWN_UIS;
  const { service } = peers.loadServiceCtor("fastwarc", peers.resolveServiceProto(fastwarc, [peers.PEER_PROTOS_DIR]));
  const server = new grpc.Server();
  server.addService(service, {
    ParseWarc: (call) => {
      call.on("data", () => {});
      call.on("end", () => call.emit("error", { code: grpc.status.INVALID_ARGUMENT, details: "no WARC header" }));
    },
  });
  const port = await new Promise((resolve, reject) => {
    server.bindAsync("127.0.0.1:0", grpc.ServerCredentials.createInsecure(), (error, bound) => (error ? reject(error) : resolve(bound)));
  });
  t.after(() => server.forceShutdown());
  const base = await startBridge(t, { FASTWARC_TARGET: `127.0.0.1:${port}` });

  const lines = await postWarc(base);
  assert.deepEqual(lines.map((line) => line.type), ["error", "done"]);
  assert.ok(lines[0].message.includes("no WARC header"), lines[0].message);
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
