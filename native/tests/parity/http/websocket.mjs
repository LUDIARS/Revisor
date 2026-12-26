// WebSocket parity for /v1/pr-events: the same raw bytes go to a node:http server with
// src/pr-websocket.mjs attached and to `revisor-native serve-bridge`, and every byte that
// comes back (rejects, the 101 handshake, a published event, pong, the close frame) must match.

import { spawn } from "node:child_process";
import { EventEmitter } from "node:events";
import { mkdtempSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { connect } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "../lines.mjs";
import { writeAllowedHosts, readAllowedHosts } from "../../../../src/config.mjs";
import { attachPrWebSocket } from "../../../../src/pr-websocket.mjs";
import { removeFixture } from "../../../../test/helpers/fixture-cleanup.mjs";

const SESSION = "ws-session-token";
const KEY = "dGhlIHNhbXBsZSBub25jZQ==";

/** One side under test: something that accepts a TCP connection on `port`. */
async function nodeSide(env) {
  const listeners = new Set();
  const eventStream = { subscribe: (listener) => { listeners.add(listener); return () => listeners.delete(listener); } };
  const relay = new EventEmitter();
  const side = { remote: null };
  const server = createServer((request, response) => response.writeHead(404).end());
  server.on("upgrade", (request, socket, head) => {
    const remoteAddress = side.remote ?? request.socket.remoteAddress;
    const copy = Object.create(request, { socket: { value: { remoteAddress } } });
    relay.emit("upgrade", copy, socket, head);
  });
  const hub = attachPrWebSocket({ server: relay, eventStream, sessionToken: SESSION, allowedHosts: () => readAllowedHosts(env) });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  return Object.assign(side, {
    port: server.address().port,
    setRemote(address) { side.remote = address; },
    publish(event) { for (const listener of listeners) listener(event); },
    async close() {
      hub.close();
      server.closeAllConnections?.();
      await new Promise((resolve) => server.close(resolve));
    },
  });
}

async function nativeSide(bin, env) {
  const child = spawn(bin, ["serve-bridge"], { stdio: ["pipe", "pipe", "inherit"] });
  const lines = createInterface({ input: child.stdout });
  const send = (message) => child.stdin.write(JSON.stringify(message) + "\n");
  const first = new Promise((resolve) => lines.once("line", (line) => resolve(JSON.parse(line))));
  send({ env, cwd: process.cwd(), sessionToken: SESSION });
  const ready = await first;
  if (ready.startError !== undefined) throw new Error(`serve-bridge did not start: ${ready.startError}`);
  let remoteTaken = null;
  lines.on("line", (line) => {
    // The upgrade path asks nothing; any question is a bug in the bridge or this script.
    const message = JSON.parse(line);
    if (message.remoteSet === true) {
      remoteTaken?.();
      return;
    }
    send({ reply: { error: { name: "Error", message: `unexpected question ${JSON.stringify(message)}`, isError: true } } });
  });
  return {
    port: ready.port,
    /** Resolves once the bridge has taken the address, so the next request is handled with it. */
    setRemote(address) {
      return new Promise((resolve) => {
        remoteTaken = resolve;
        send({ remote: address });
      });
    },
    publish(event) { send({ publish: event }); },
    async close() {
      send({ stop: true });
      await new Promise((resolve) => child.once("exit", resolve));
    },
  };
}

/** A raw client: write bytes, collect what arrives, and wait for quiet or close. */
function client(port) {
  const socket = connect(port, "127.0.0.1");
  let received = Buffer.alloc(0);
  let closed = false;
  let wake = null;
  socket.on("data", (chunk) => { received = Buffer.concat([received, chunk]); wake?.(); });
  socket.on("close", () => { closed = true; wake?.(); });
  socket.on("error", () => {});
  const opened = new Promise((resolve) => socket.once("connect", resolve));
  return {
    async write(bytes) { await opened; socket.write(bytes); },
    /** Waits until `done(received)` or the socket closes or 1.5 s pass; returns and clears what came. */
    async take(done = () => false) {
      const deadline = Date.now() + 1500;
      while (!closed && !done(received) && Date.now() < deadline) {
        await new Promise((resolve) => { wake = resolve; setTimeout(resolve, 50); });
      }
      const value = received;
      received = Buffer.alloc(0);
      return { bytes: value.toString("latin1"), closed };
    },
    end() { socket.destroy(); },
  };
}

function maskedFrame(opcode, payload = "") {
  const data = Buffer.from(payload, "utf8");
  const mask = Buffer.from([1, 2, 3, 4]);
  const body = Buffer.from(data.map((byte, index) => byte ^ mask[index % 4]));
  return Buffer.concat([Buffer.from([0x80 | opcode, 0x80 | data.length]), mask, body]);
}

function upgradeRequest({ method = "GET", path = "/v1/pr-events", host = "127.0.0.1:4240", origin, protocol, key = KEY, version = "13", upgrade = "websocket", extra = "" } = {}) {
  const lines = [`${method} ${path} HTTP/1.1`, `Host: ${host}`, "Connection: Upgrade"];
  if (upgrade !== null) lines.push(`Upgrade: ${upgrade}`);
  if (origin !== null) lines.push(`Origin: ${origin ?? `http://${host}`}`);
  if (protocol !== null) lines.push(`Sec-WebSocket-Protocol: ${protocol ?? `chat, revisor-session.${SESSION}`}`);
  if (key !== null) lines.push(`Sec-WebSocket-Key: ${key}`);
  if (version !== null) lines.push(`Sec-WebSocket-Version: ${version}`);
  if (method !== "GET") lines.push("Content-Length: 0");
  return lines.join("\r\n") + "\r\n" + extra + "\r\n";
}

const headersDone = (bytes) => bytes.includes("\r\n\r\n");

const rejects = [
  ["wrong path", upgradeRequest({ path: "/v1/other" })],
  ["query on the path", upgradeRequest({ path: "/v1/pr-events?x=1" })],
  ["not loopback", upgradeRequest(), "10.0.0.8"],
  ["mapped loopback", upgradeRequest(), "::ffff:127.0.0.1"],
  ["host not allowed", upgradeRequest({ host: "evil.example" })],
  ["origin of another host", upgradeRequest({ origin: "http://evil.example" })],
  ["no origin", upgradeRequest({ origin: null })],
  ["origin that is not a URL", upgradeRequest({ origin: "nonsense" })],
  ["no session protocol", upgradeRequest({ protocol: "chat" })],
  ["wrong session token", upgradeRequest({ protocol: "revisor-session.nope" })],
  ["short key", upgradeRequest({ key: "c2hvcnQ=" })],
  ["no key", upgradeRequest({ key: null })],
  ["key with junk", upgradeRequest({ key: "dGhlIHNhbXBsZSBub25jZQ==!!" })],
  ["version 12", upgradeRequest({ version: "12" })],
  ["no version", upgradeRequest({ version: null })],
  ["upgrade to h2c", upgradeRequest({ upgrade: "h2c" })],
  ["upgrade in capitals", upgradeRequest({ upgrade: "WebSocket" })],
  ["POST", upgradeRequest({ method: "POST" })],
  ["host that is not a URL", upgradeRequest({ host: "a b" })],
  ["allowed external host", upgradeRequest({ host: "tool.example" })],
];

async function compare(name, run, sides) {
  const outcomes = [];
  for (const side of sides) outcomes.push(JSON.stringify(await run(side)));
  if (process.env.PARITY_SHOW) console.log(name, outcomes[0].slice(0, 400));
  return outcomes[0] === outcomes[1]
    ? { name, ok: true }
    : { name, ok: false, node: JSON.parse(outcomes[0]), native: JSON.parse(outcomes[1]) };
}

export async function runWebSocketParity(bin) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-ws-parity-"));
  const env = { REVISOR_CONFIG_PATH: join(directory, "config.json"), REVISOR_KEY_PATH: join(directory, "config.key") };
  writeAllowedHosts(["tool.example"], env);
  const results = [];
  const sides = [await nodeSide(env), await nativeSide(bin, env)];
  try {
    for (const [name, raw, remote] of rejects) {
      results.push(await compare(name, async (side) => {
        await side.setRemote(remote ?? null);
        const socket = client(side.port);
        await socket.write(raw);
        const answer = await socket.take(headersDone);
        socket.end();
        await side.setRemote(null);
        return answer.bytes;
      }, sides));
    }

    results.push(await compare("handshake, event, ping, close", async (side) => {
      const socket = client(side.port);
      const steps = [];
      await socket.write(upgradeRequest({ host: "localhost:4240", protocol: `revisor-session.${SESSION}` }));
      steps.push((await socket.take(headersDone)).bytes);
      side.publish({ type: "pull_request.updated", id: "pr-1", title: "境界" });
      steps.push((await socket.take((bytes) => bytes.length > 0)).bytes);
      side.publish({ type: "large", text: "x".repeat(300) });
      steps.push((await socket.take((bytes) => bytes.length >= 300)).bytes);
      await socket.write(maskedFrame(0x9, "hi"));
      steps.push((await socket.take((bytes) => bytes.length >= 2)).bytes);
      await socket.write(maskedFrame(0x1, "ignored"));
      steps.push((await socket.take(() => false)).bytes);
      await socket.write(maskedFrame(0x8));
      const closing = await socket.take(() => false);
      steps.push(closing.bytes, closing.closed);
      socket.end();
      return steps;
    }, sides));

    results.push(await compare("bytes after the handshake", async (side) => {
      const socket = client(side.port);
      await socket.write(upgradeRequest() + maskedFrame(0x9, "early").toString("latin1"));
      const answer = await socket.take(() => false);
      socket.end();
      return answer.bytes;
    }, sides));

    writeFileSync(env.REVISOR_CONFIG_PATH, "{ not json");
    results.push(await compare("unreadable allowed hosts", async (side) => {
      const socket = client(side.port);
      await socket.write(upgradeRequest());
      const answer = await socket.take(headersDone);
      socket.end();
      return answer.bytes;
    }, sides));
  } finally {
    for (const side of sides) await side.close();
    removeFixture(directory);
  }
  return results;
}
