// What the tests of `revisor-native serve` share: a temporary root, git checkouts, and a server on a state
// DB of its own. The Node modules only seed that DB.
import { execFileSync, spawn } from "node:child_process";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { randomBytes } from "node:crypto";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
export const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) if (name.startsWith("REVISOR_")) delete process.env[name];
const { LocalPrStore } = await load("src/state-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const { writeWorkflowToken } = await load("src/config.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
export const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
// A made-up token for the temporary config only.
export const WORKFLOW_TOKEN = `test-${randomBytes(9).toString("base64url")}`;

export const root = mkdtempSync(join(tmpdir(), "revisor-serve-test-"));
/** Programs put here come first on the server's PATH. */
export const tools = join(root, "tools");
mkdirSync(tools);
export const cleanUp = () => rmSync(root, { recursive: true, force: true, maxRetries: 20, retryDelay: 200 });

/** A repository with `main` and the branches feat/ready and feat/clash, each one commit ahead. */
export function checkout(name) {
  const path = join(root, name);
  mkdirSync(path);
  const git = (...gitArgs) => execFileSync("git", ["-c", "user.name=test", "-c", "user.email=test@localhost", ...gitArgs],
    { cwd: path, encoding: "utf8" }).trim();
  const commit = (branch, text) => {
    git("switch", "-q", "-C", branch, "main");
    writeFileSync(join(path, "file.txt"), text);
    git("commit", "-q", "-am", `${branch} の変更`);
    return git("rev-parse", "HEAD");
  };
  git("init", "-q", "-b", "main");
  writeFileSync(join(path, "file.txt"), "first\n");
  writeFileSync(join(path, ".revisor-version"), "0.1.0\n");
  git("add", "-A");
  git("commit", "-q", "-m", "first");
  const base = git("rev-parse", "HEAD");
  const ready = commit("feat/ready", "ready\n");
  commit("feat/clash", "clash\n");
  git("switch", "-q", "main");
  return { path, base, ready, git };
}

export const freePort = () => new Promise((ready, reject) => {
  const server = createServer();
  server.once("error", reject);
  server.listen(0, "127.0.0.1", () => { const { port } = server.address(); server.close(() => ready(port)); });
});

/** The names on this machine that a test gave the link between services. */
const linkNames = () => Object.fromEntries(Object.entries(process.env).filter(([name]) => name.startsWith("REVISOR_SERVICE_LINK_")));

/**
 * A server on the state DB of `name` with `sources` registered; a name used before goes on with the DB it left.
 * `configure(environment, directory)` runs before the server starts.
 */
export async function serve(name, sources, seed, configure) {
  const directory = join(root, name);
  mkdirSync(directory, { recursive: true });
  const environment = { REVISOR_CONFIG_PATH: join(directory, "config.json"), REVISOR_KEY_PATH: join(directory, "config.key") };
  writeWorkflowToken(WORKFLOW_TOKEN, environment);
  const store = new LocalPrStore({ path: join(directory, "revisor.db"), database: resolveDbTarget({}), legacyPath: join(directory, "revisor.state.json") });
  for (const [repository, source] of Object.entries(sources)) {
    await store.registerRepository({ repository, rootPath: source.path, baseRef: "main", testCases: source.testCases ?? [{ name: "unit", command: "true" }] });
  }
  const seeded = seed ? await seed(store) : null;
  await store.close();
  await configure?.(environment, directory);
  const port = await freePort();
  const child = spawn(bin, ["serve", "--port", String(port)], {
    cwd: directory,
    env: { ...linkNames(), PATH: `${tools}${delimiter}${process.env.PATH}`, HOME: directory, ...environment },
    stdio: ["ignore", "pipe", "inherit"],
  });
  let output = "";
  child.stdout.on("data", (chunk) => { output += chunk; });
  await new Promise((ready, reject) => {
    child.once("exit", (code) => reject(new Error(`revisor-native serve exited with ${code}`)));
    child.stdout.on("data", (chunk) => { if (String(chunk).includes(`http://127.0.0.1:${port}`)) ready(); });
  });
  const send = async (method, path, body, headers) => {
    const started = performance.now();
    const response = await fetch(`http://127.0.0.1:${port}${path}`, {
      method,
      headers: { authorization: `Bearer ${WORKFLOW_TOKEN}`, ...(body ? { "content-type": "application/json" } : {}), ...headers },
      body: body ? JSON.stringify(body) : undefined,
    });
    const value = await response.json();
    return { status: response.status, value, ms: performance.now() - started };
  };
  const stop = async (signal = "SIGTERM") => {
    child.removeAllListeners("exit");
    if (child.exitCode !== null || child.signalCode !== null) return;
    await new Promise((done) => { child.once("exit", done); child.kill(signal); });
  };
  const submit = (head_ref) => send("POST", "/v1/local-prs", { repository: "Example/Free", title: `${head_ref} の提出`,
    body: "## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く", head_ref, author: "author" });
  const page = async () => (await fetch(`http://127.0.0.1:${port}/`)).text();
  return { directory, port, seeded, send, submit, stop, page, output: () => output };
}

export const waitFor = async (check, ms) => {
  const until = Date.now() + ms;
  for (;;) {
    const found = await check();
    if (found || Date.now() > until) return found;
    await new Promise((next) => setTimeout(next, 100));
  }
};

let failures = 0;
export const expect = (label, ok, detail) => {
  if (!ok) failures += 1;
  console.log(`${ok ? "ok" : "FAIL"} ${label}${ok ? "" : `: ${String(JSON.stringify(detail)).slice(0, 800)}`}`);
};
/** Prints the count and ends the process with it. */
export function finish(title) {
  console.log(failures ? `${title}: ${failures} check(s) failed` : `${title}: every check passed`);
  process.exit(failures ? 1 : 0);
}
