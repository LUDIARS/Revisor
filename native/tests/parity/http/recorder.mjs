// The recording side of http-parity.mjs.
//
// A handler the tests make with createRequestHandler / createUiRequestHandler is wrapped. For
// every request the wrapper
//   1. reads the request body, snapshots the config files of the handler's env,
//   2. runs the Node handler with every service recorded in order (name, arguments, result),
//   3. puts the config files back as they were and sends the same request to
//      `revisor-native serve-bridge` (one per handler, so its caches and allowed hosts live as
//      long as the Node handler's), answering each service call from the recording,
//   4. compares status, headers (but Date / Connection / Content-Length), body, the service
//      calls and the config the request leaves, then restores what the Node handler left.
// Differences go to $PARITY_REPORT as JSON lines; the test itself sees only the Node handler.
import { AsyncLocalStorage } from "node:async_hooks";
import { spawn } from "node:child_process";
import { appendFileSync, existsSync, readFileSync, rmSync, writeFileSync, mkdirSync } from "node:fs";
import { connect } from "node:net";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);

const config = await load("src/config.mjs");
const { RevisorError } = await load("src/errors.mjs");
const { QuizRequestError } = await load("src/quiz-service.mjs");
const { HandoffTransitionConflictError } = await load("src/push-handoff-store.mjs");
const { collectRepositoryChanges } = await load("src/repository-changes.mjs");
const { collectServiceVersions } = await load("src/service-version.mjs");
const { git } = await load("src/workspace.mjs");
const { listLocalReleaseTags } = await load("src/git-publication.mjs");
const pages = new Map([
  ["/", (await load("src/ui-pr-board-page.mjs")).renderPrBoardPage],
  ["/dashboard", (await load("src/ui-dashboard-page.mjs")).renderDashboardPage],
  ["/releases", (await load("src/ui-release-page.mjs")).renderReleasePage],
  ["/settings", (await load("src/ui-settings-page.mjs")).renderSettingsPage],
  ["/quizzes", (await load("src/ui-quiz-page.mjs")).renderQuizPage],
]);

const bin = process.env.PARITY_BIN;
const reportPath = process.env.PARITY_REPORT;
const show = process.env.PARITY_SHOW === "1";

function report(entry) {
  if (reportPath) appendFileSync(reportPath, JSON.stringify(entry) + "\n");
  if (show) process.stderr.write(`[http-parity] ${JSON.stringify(entry)}\n`);
}

// The test that is running (node:test sets no global; the stack names the file).
function where() {
  const line = (new Error().stack ?? "").split("\n").find((frame) => /\/test\/|\/cases[^/]*\.test\.mjs/.test(frame));
  return line ? line.trim().replace(/^at\s+/, "").replace(repoRoot + "/", "") : "?";
}

// ---- values on the wire ------------------------------------------------------------------------

function wire(value) {
  if (value === undefined) return undefined;
  return JSON.parse(JSON.stringify(value, (key, item) =>
    item instanceof Map ? { $map: [...item.entries()] } : item));
}

function errorName(error) {
  if (error instanceof QuizRequestError) return "QuizRequestError";
  if (error instanceof HandoffTransitionConflictError) return "HandoffTransitionConflictError";
  if (error instanceof RevisorError) return "RevisorError";
  return error?.constructor?.name ?? "Error";
}

function wireError(error) {
  const out = {
    name: errorName(error),
    message: error instanceof Error ? String(error.message) : String(error?.message ?? ""),
    isError: error instanceof Error,
  };
  if (typeof error?.status === "number") out.status = error.status;
  if (error?.body !== undefined) out.body = wire(error.body);
  return out;
}

// ---- recording the services --------------------------------------------------------------------

const current = new AsyncLocalStorage();
const identities = new WeakMap();
let nextIdentity = 1;

function identityOf(value) {
  if (value === null || typeof value !== "object") return "";
  if (!identities.has(value)) identities.set(value, `object-${nextIdentity++}`);
  return identities.get(value);
}

function recordCall(name, args, invoke, wrapResult) {
  const record = current.getStore();
  const entry = record ? { name, args: wire(args) ?? [] } : null;
  if (entry) record.calls.push(entry);
  const settle = (value) => {
    if (entry) {
      if (value === undefined) entry.outcome = { undefined: true };
      else entry.outcome = { value: wire(value) };
      entry.identity = identityOf(value);
    }
    return wrapResult ? wrapResult(value) : value;
  };
  const fail = (error) => {
    if (entry) entry.outcome = { error: wireError(error) };
    throw error;
  };
  let result;
  try {
    result = invoke();
  } catch (error) {
    fail(error);
  }
  if (result && typeof result.then === "function") return result.then(settle, fail);
  return settle(result);
}

function recorded(target, prefix) {
  if (target === null || target === undefined || typeof target !== "object") return target;
  return new Proxy(target, {
    get(object, property, receiver) {
      const value = Reflect.get(object, property, receiver);
      if (typeof property !== "string") return value;
      if (property === "store" && value && typeof value === "object") return recorded(value, `${prefix}.store`);
      if (typeof value !== "function") return value;
      return (...args) => recordCall(`${prefix}.${property}`, args, () => value.apply(object, args));
    },
  });
}

function recordedDeps(options) {
  const out = { ...options };
  for (const name of ["queue", "reviewWorkers", "pullRequestDiffs", "localPrService", "releaseService", "quizService"]) {
    if (name in options) out[name] = recorded(options[name], name);
  }
  if (typeof options.publishPending === "function") {
    out.publishPending = (...args) => recordCall("publishPending", args, () => options.publishPending(...args));
  }
  if (typeof options.pushHandoffLedger === "function") {
    out.pushHandoffLedger = (...args) => recordCall("pushHandoffLedger", args, () => options.pushHandoffLedger(...args),
      (ledger) => recorded(ledger, "pushHandoffLedger"));
  }
  return out;
}

// What `Services::has` answers: the member is not nullish (with the handler's defaults).
function presence(options, name) {
  const defaults = { reviewWorkers: null, pullRequestDiffs: null, quizService: null };
  let value = { ...defaults, ...options };
  for (const part of name.split(".")) {
    if (value === null || value === undefined) return false;
    value = value[part];
  }
  return value !== null && value !== undefined;
}

// ---- config files ------------------------------------------------------------------------------

function configFiles(env) {
  const path = config.resolveConfigPath?.(env) ?? env.REVISOR_CONFIG_PATH;
  const files = [path];
  if (env.REVISOR_KEY_PATH) files.push(env.REVISOR_KEY_PATH);
  else if (path) files.push(join(dirname(path), "config.key"));
  return files.filter(Boolean);
}

function snapshot(env) {
  return configFiles(env).map((path) => [path, existsSync(path) ? readFileSync(path) : null]);
}

function restore(files) {
  for (const [path, bytes] of files) {
    if (bytes === null) rmSync(path, { force: true });
    else {
      mkdirSync(dirname(path), { recursive: true });
      writeFileSync(path, bytes);
    }
  }
}

function configState(env) {
  const attempt = (read) => {
    try {
      return { value: read() };
    } catch (error) {
      return { error: error?.message };
    }
  };
  return {
    settings: attempt(() => config.readSettings(env)),
    allowedHosts: attempt(() => config.readAllowedHosts(env)),
    workflowToken: attempt(() => config.readWorkflowToken(env)),
    githubApp: attempt(() => config.readGitHubAppCredentials?.(env) ?? null),
  };
}

// ---- the native bridge -------------------------------------------------------------------------

const bridges = new Set();
process.on("exit", () => {
  for (const bridge of bridges) bridge.child.kill();
});

class Bridge {
  constructor({ env, cwd, sessionToken, mode }) {
    this.child = spawn(bin, ["serve-bridge"], { stdio: ["pipe", "pipe", "inherit"] });
    bridges.add(this);
    this.lines = createInterface({ input: this.child.stdout });
    this.queue = [];
    this.waiters = [];
    this.lines.on("line", (line) => {
      const message = JSON.parse(line);
      const waiter = this.waiters.shift();
      if (waiter) waiter(message);
      else this.queue.push(message);
    });
    const stringEnv = Object.fromEntries(Object.entries(env).filter(([, value]) => typeof value === "string"));
    this.send({ env: stringEnv, cwd, sessionToken: sessionToken ?? "", ...(mode === "ui" ? { mode } : {}) });
    this.ready = this.next().then((message) => {
      if (message.startError !== undefined) throw new Error(`serve-bridge did not start: ${message.startError}`);
      this.port = message.port;
    });
    this.idle();
  }

  send(message) {
    this.child.stdin.write(JSON.stringify(message) + "\n");
  }

  next() {
    if (this.queue.length) return Promise.resolve(this.queue.shift());
    return new Promise((resolveMessage) => this.waiters.push(resolveMessage));
  }

  idle() {
    this.child.unref();
    this.child.stdout.unref?.();
    this.child.stdin.unref?.();
  }

  busy() {
    this.child.ref();
    this.child.stdout.ref?.();
    this.child.stdin.ref?.();
  }
}

/** Sends `raw` to the bridge and answers its questions until the response is complete. */
async function exchange(bridge, raw, answer) {
  await bridge.ready;
  const socket = connect(bridge.port, "127.0.0.1");
  const chunks = [];
  let done = false;
  let wake = null;
  const finished = new Promise((resolveDone, rejectDone) => {
    socket.on("data", (chunk) => chunks.push(chunk));
    socket.on("close", () => resolveDone());
    socket.on("error", rejectDone);
  }).finally(() => {
    done = true;
    wake?.(null);
  });
  socket.write(raw);
  // Questions arrive on stdout while the request runs; the response ends with the socket.
  while (!done) {
    let message;
    if (bridge.queue.length) message = bridge.queue.shift();
    else {
      message = await new Promise((resolveMessage) => {
        wake = resolveMessage;
        bridge.waiters.push(resolveMessage);
      });
      const index = bridge.waiters.indexOf(wake);
      if (index !== -1) bridge.waiters.splice(index, 1);
      wake = null;
    }
    if (message === null) break;
    const { reply, identity } = await answer(message);
    bridge.send({ reply, ...(identity ? { identity } : {}) });
  }
  await finished;
  return Buffer.concat(chunks);
}

function parseResponse(bytes) {
  const text = bytes.toString("latin1");
  const end = text.indexOf("\r\n\r\n");
  const head = text.slice(0, end).split("\r\n");
  const [, status] = head[0].split(" ");
  const headers = head.slice(1).map((line) => {
    const colon = line.indexOf(":");
    return [line.slice(0, colon), Buffer.from(line.slice(colon + 1).trim(), "latin1").toString("latin1")];
  });
  return { status: Number(status), headers, body: bytes.subarray(Buffer.byteLength(text.slice(0, end + 4), "latin1")).toString("utf8") };
}

function rawRequest({ method, url, headers, body }) {
  const lines = [`${method} ${url} HTTP/1.1`];
  for (const [name, value] of Object.entries(headers ?? {})) {
    if (value === undefined) continue;
    if (/^(content-length|transfer-encoding|connection)$/i.test(name)) continue;
    for (const item of Array.isArray(value) ? value : [value]) lines.push(`${name}: ${item}`);
  }
  lines.push(`Content-Length: ${body.length}`, "Connection: close", "", "");
  return Buffer.concat([Buffer.from(lines.join("\r\n"), "latin1"), body]);
}

function sendable({ method, url, headers }) {
  const latin1 = (text) => typeof text === "string" && /^[ -~\u0080-ÿ\t]*$/.test(text);
  if (!/^[A-Z]+$/.test(method ?? "") || !/^[!-~]+$/.test(url ?? "/")) return false;
  return Object.entries(headers ?? {}).every(([name, value]) => value === undefined
    || (/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(name)
      && (Array.isArray(value) ? value : [value]).every((item) => latin1(String(item)))));
}

// ---- the wrapper -------------------------------------------------------------------------------

const ignoredHeaders = new Set(["date", "connection", "content-length", "keep-alive", "transfer-encoding"]);
const replays = [];
let replayChain = Promise.resolve();

export function recordingHandler(create, options, mode) {
  const node = create(recordedDeps(options));
  const env = options.env ?? process.env;
  let bridge = null;
  const presenceNames = [
    "reviewWorkers", "reviewWorkers.progress", "pullRequestDiffs", "quizService", "localPrService.store",
    "localPrService.store.listRepositories", "localPrService.getRepository", "localPrService.readReviewReports",
  ];
  return async (request, response) => {
    const chunks = [];
    if (typeof request[Symbol.asyncIterator] === "function") {
      for await (const chunk of request) chunks.push(Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk));
    }
    const body = Buffer.concat(chunks);
    const copy = {
      method: request.method,
      url: request.url,
      headers: request.headers,
      socket: { remoteAddress: request.socket?.remoteAddress },
      async *[Symbol.asyncIterator]() {
        if (body.length) yield body;
      },
    };
    const before = snapshot(env);
    const record = {
      calls: [],
      has: Object.fromEntries(presenceNames.map((name) => [name, presence(options, name)])),
    };
    const written = { status: 0, headers: {}, body: "" };
    const capture = {
      writeHead(status, headers = {}) {
        written.status = status;
        written.headers = headers;
        return capture;
      },
      end(text = "") {
        written.raw = text;
        written.body = Buffer.isBuffer(text) ? text.toString("utf8") : String(text);
        return capture;
      },
    };
    let threw = null;
    try {
      await current.run(record, () => node(copy, capture));
    } catch (error) {
      threw = error;
    }
    const test = where();
    const replay = replayChain.then(async () => {
      if (threw || !written.status) {
        report({ test, url: request.url, skipped: threw ? `node threw: ${threw.message}` : "node wrote nothing" });
        return;
      }
      if (!sendable(copy)) {
        report({ test, url: request.url, skipped: "request cannot be sent as HTTP/1.1 bytes" });
        return;
      }
      const after = snapshot(env);
      const nodeState = configState(env);
      restore(before);
      bridge ??= new Bridge({ env, cwd: options.cwd ?? process.cwd(), sessionToken: options.sessionToken, mode });
      bridge.busy();
      bridge.send({ remote: copy.socket.remoteAddress ?? "" });
      const differences = [];
      const pending = [...record.calls];
      const answer = async (message) => {
        if (message.ask === "has") return { reply: { value: Boolean(record.has[message.name]) } };
        if (message.ask === "page") {
          const render = pages.get(message.pathname);
          return { reply: { value: render ? render(message.token) : null } };
        }
        if (message.name === "collectRepositoryChanges" || message.name === "collectServiceVersions") {
          return { reply: await helper(message, pending, differences) };
        }
        const expected = pending.shift();
        if (!expected) {
          differences.push({ extraCall: message.name, args: message.args });
          return { reply: { error: { name: "Error", message: "unexpected call", isError: true } } };
        }
        if (expected.name !== message.name || clockFree(expected.args) !== clockFree(message.args)) {
          differences.push({ call: { node: [expected.name, expected.args], native: [message.name, message.args] } });
        }
        return { reply: expected.outcome, identity: expected.identity };
      };
      let native;
      try {
        native = parseResponse(await exchange(bridge, rawRequest({ ...copy, body }), answer));
      } catch (error) {
        differences.push({ exchange: error.message });
      }
      if (pending.length) differences.push({ missingCalls: pending.map((call) => call.name) });
      const nativeState = configState(env);
      restore(after);
      bridge.idle();
      if (native) {
        if (native.status !== written.status) differences.push({ status: { node: written.status, native: native.status } });
        const nodeHeaders = Object.entries(written.headers).map(([name, value]) => [name, String(value)]);
        const nativeHeaders = native.headers.filter(([name]) => !ignoredHeaders.has(name.toLowerCase()));
        if (JSON.stringify(nodeHeaders) !== JSON.stringify(nativeHeaders)) {
          differences.push({ headers: { node: nodeHeaders, native: nativeHeaders } });
        }
        if (native.body !== written.body) differences.push({ body: { node: written.body, native: native.body } });
      }
      if (JSON.stringify(normalizeState(nodeState)) !== JSON.stringify(normalizeState(nativeState))) {
        differences.push({ config: { node: nodeState, native: nativeState } });
      }
      report({ test, method: copy.method, url: copy.url, status: written.status, ok: differences.length === 0, differences });
    });
    replayChain = replay.catch(() => {});
    replays.push(replay);
    // The test only sees Node's response once the replay is over, so its cleanup cannot race the replay.
    await replay.catch(() => {});
    if (threw) throw threw;
    if (written.status) response.writeHead(written.status, written.headers);
    response.end(written.raw ?? "");
  };
}

/**
 * Both sides stamp "now" into some records (bypassReviewed's reviewedAt). An ISO timestamp within a
 * minute of the replay is the clock, not data, so it compares as a placeholder.
 */
function clockFree(value) {
  const now = Date.now();
  return JSON.stringify(value, (_, item) => {
    if (typeof item === "string" && /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/.test(item)
      && Math.abs(Date.parse(item) - now) < 60_000) return "<now>";
    return item;
  });
}

function normalizeState(state) {
  // Key files are random; the values read back through them are what must agree.
  return state;
}

/** The route helpers the Node handler imports directly run here, on the recorded services. */
async function helper(message, pending, differences) {
  const replayed = (name) => async (...args) => {
    const expected = pending.shift();
    if (!expected || expected.name !== name || JSON.stringify(expected.args) !== JSON.stringify(wire(args))) {
      differences.push({ helperCall: { node: expected ? [expected.name, expected.args] : null, native: [name, wire(args)] } });
    }
    if (!expected) return undefined;
    if (expected.outcome.error) throw Object.assign(new Error(expected.outcome.error.message), expected.outcome.error);
    return expected.outcome.undefined ? undefined : expected.outcome.value;
  };
  try {
    const [input] = message.args;
    let value;
    if (message.name === "collectRepositoryChanges") {
      const store = new Proxy({}, { get: (_, property) => replayed(`localPrService.store.${String(property)}`) });
      value = await collectRepositoryChanges({
        repository: input.repository, from: input.from, to: input.to, store, runGit: git, listTags: listLocalReleaseTags,
      });
    } else {
      value = await collectServiceVersions(input.services, {
        cwd: input.cwd,
        repositories: input.repositories,
        releaseState: replayed("releaseService.releaseState"),
      });
    }
    return value === undefined ? { undefined: true } : { value: wire(value) };
  } catch (error) {
    return { error: wireError(error) };
  }
}

export async function settled() {
  await Promise.allSettled(replays);
}
