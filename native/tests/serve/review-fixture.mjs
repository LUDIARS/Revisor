// What the tests that follow a real review share: a repository with a branch to review, an Anatomia that answers when the
// test lets it, stand-ins for the checks that are Node's, and the calls of a page.
import { mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { checkout, load, root, serve, waitFor } from "./harness.mjs";

const { readSettings, writeSettings } = await load("src/config.mjs");
export const free = { ...checkout("Free"), testCases: [{ name: "unit", command: "true" }, { name: "結合テスト", command: "true" }] };
export const hold = join(root, "anatomia-waits");
export const broken = join(root, "anatomia-is-broken");
mkdirSync(join(root, "Excubitor", "catalog"), { recursive: true });
mkdirSync(join(root, "Anatomia", "bin"), { recursive: true });
writeFileSync(join(root, "Anatomia", "bin", "anatomia.mjs"), `
import { existsSync } from "node:fs";
const [command, sub] = process.argv.slice(2);
if (command === "pr-review") {
  if (existsSync(${JSON.stringify(broken)})) process.exit(1);
  const until = Date.now() + 30000;
  while (existsSync(${JSON.stringify(hold)}) && Date.now() < until) await new Promise((next) => setTimeout(next, 50));
}
const analysis = { availability: { status: "available" }, domain: { hasTargetDomain: true, targetDomains: [{ name: "sample" }], unassignedAnchors: [] },
  quality: { changedFunctions: [], changedOrphans: [], complexity: { score: 100, functions: 1 }, functionComplexity: [] },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] } };
const answers = { "pr-review": analysis, review: {}, project: sub === "list" ? { projects: [] } : { id: "p1" } };
console.log(JSON.stringify(answers[command] ?? {}));
`);

// The Praesidium scan and the dependency row are Node's: stand-ins that pass, so that the registered tests run.
const nodeRoot = join(root, "node-root");
mkdirSync(join(nodeRoot, "src", "praesidium"), { recursive: true });
writeFileSync(join(nodeRoot, "src", "praesidium", "cli.mjs"), `console.log(JSON.stringify({ status: "passed", durationMs: 1 }));`);
mkdirSync(join(nodeRoot, "native", "node-bridge"), { recursive: true });
writeFileSync(join(nodeRoot, "native", "node-bridge", "native-deps-check.mjs"), `console.log(JSON.stringify({ row: null }));`);

const configure = (environment) => writeSettings({ ...readSettings(environment), anatomiaFolder: join(root, "Anatomia"),
  securityScanEnabled: false, costValidationSkipReview: true, costValidationSkipGenius: true, costValidationSkipAnatomiaDomain: true,
  concordiaContextEnabled: false }, Object.assign(environment, { REVISOR_NODE_ROOT: nodeRoot }));

/** The page's calls: its session token is in the page. */
export async function open() {
  const server = await serve("reviews", { "Example/Free": free }, null, configure);
  const html = await server.page();
  const session = { "x-revisor-session": /nonce="([^"]+)"/.exec(html)[1] };
  const api = (method, path, body) => server.send(method, path, body, session);
  /** The WebSocket of a page: the messages it got, and `take(found)` for the first one that fits. */
  const connect = async () => {
    const socket = new WebSocket(`ws://127.0.0.1:${server.port}/v1/pr-events`,
      { protocols: [`revisor-session.${session["x-revisor-session"]}`], headers: { origin: `http://127.0.0.1:${server.port}` } });
    const messages = [];
    let closed = false;
    socket.addEventListener("message", ({ data }) => messages.push(JSON.parse(data)));
    socket.addEventListener("close", () => { closed = true; });
    await new Promise((ready, reject) => { socket.addEventListener("open", ready); socket.addEventListener("error", reject); });
    return { messages, send: (message) => socket.send(typeof message === "string" ? message : JSON.stringify(message)),
      take: (found, ms = 10_000) => waitFor(async () => messages.find(found), ms), closed: () => waitFor(async () => closed, 3000), close: () => socket.close() };
  };
  return { ...server, api, connect, retry: (id, chain, fields = {}) =>
    api("POST", `/api/local-prs/${id}/retry`, { ...fields, ctx: { chain, call: "1", unitLimit: 256 } }) };
}
export const unit = (answer, name) => answer.value.trace?.find((row) => row.name === name);
/** The first answer `done` accepts, or the last one after ten seconds. */
export async function readUntil(api, chain, done) {
  let answer;
  await waitFor(async () => {
    answer = await api("GET", `/api/chains/${chain}/1?afterSeq=0`);
    return done(answer);
  }, 10_000);
  return answer;
}

/** Commits `text` as `file` on feat/ready. */
export function move(text, file = "file.txt") {
  free.git("switch", "-q", "feat/ready");
  writeFileSync(join(free.path, file), text);
  free.git("add", file);
  free.git("commit", "-q", "-m", "さらに変更");
  free.git("switch", "-q", "main");
}
// Code, not only text: the registered tests run.
move("export const answer = 42;\n", "answer.mjs");
