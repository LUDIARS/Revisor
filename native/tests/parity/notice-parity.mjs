#!/usr/bin/env node
// Stage 5e parity for the notices a review sends: the Discord and Slack webhooks
// (src/discord-webhook.mjs, src/slack-webhook.mjs), the Concordia inject and chat posts
// (src/concordia-context.mjs), the PR lifecycle senders (src/pr-lifecycle-notice.mjs), the
// per-repository notify targets (src/repository-notification.mjs), the review failure detail
// (src/review-failure-detail.mjs), the completion notice and its once-only delivery
// (src/review-completion-notice.mjs, src/completion-notice-delivery.mjs) and the encrypted webhook
// settings (src/config.mjs).
//
// Every request goes through a scripted transport on both sides that records the URL and the parsed
// body and answers from `answers`, so what would go out compares without a network.
//
//   node native/tests/parity/notice-parity.mjs --bin <build>/revisor-native
import { spawn } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);

const discord = await load("src/discord-webhook.mjs");
const slack = await load("src/slack-webhook.mjs");
const concordia = await load("src/concordia-context.mjs");
const lifecycle = await load("src/pr-lifecycle-notice.mjs");
const repositoryNotice = await load("src/repository-notification.mjs");
const failure = await load("src/review-failure-detail.mjs");
const completion = await load("src/review-completion-notice.mjs");
const delivery = await load("src/completion-notice-delivery.mjs");
const config = await load("src/config.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

const clone = (value) => (value === undefined ? undefined : JSON.parse(JSON.stringify(value)));

/** The Node twin of Posts in native/src/tools/notice_calls.cpp. */
function scripted(input) {
  const posts = [];
  let index = 0;
  const transport = async (url, init) => {
    if (init?.method !== "POST" || init?.headers?.["Content-Type"] !== "application/json") {
      throw new Error("unexpected request shape");
    }
    // Every Node sender passes AbortSignal.timeout(3_000); the signal does not expose its delay.
    posts.push({ url, body: JSON.parse(init.body), timeoutMs: init.signal ? 3000 : null });
    const answer = (input?.answers ?? [])[index++];
    if (!answer || answer.fail) throw new Error("request failed");
    return { ok: answer.status >= 200 && answer.status <= 299 };
  };
  return { posts, transport };
}

const withPosts = (run) => async (input) => {
  const { posts, transport } = scripted(input);
  const result = await run(input, transport);
  return { result, posts };
};

const repositoryDeps = (input, transport) => ({
  readSecret: (name) => {
    const value = input.secrets?.[name];
    if (value && typeof value === "object" && value.throw) throw new Error("secret unreadable");
    return value;
  },
  resolveConcordiaUrl: () => input.concordiaUrl ?? null,
  discord: (options) => discord.postDiscordWebhook({ ...options, transport }),
  slack: (options) => slack.postSlackWebhook({ ...options, transport }),
  transport,
});

/** The Node twin of completion_delivery in native/src/tools/notice_calls.cpp. */
async function deliverCompletionNotice(input) {
  const records = clone(input.records ?? {});
  const log = [];
  let ticks = 0;
  const now = () => new Date(Date.UTC(2026, 11, 1, 0, 0, ++ticks)).toISOString();
  const store = {
    updatePullRequestWith: async (id, createPatch) => {
      if (!Object.hasOwn(records, id)) throw new Error(`Local PR '${id}' was not found.`);
      const patch = await createPatch(clone(records[id]));
      log.push({ op: "updateWith", id, patch: clone(patch) });
      records[id] = clone({ ...records[id], ...patch });
      return clone(records[id]);
    },
    appendPullRequestEvent: async (id, event) => { log.push({ op: "append", id, event: clone(event) }); },
  };
  const sent = [];
  const result = await delivery.deliverCompletionNotice({
    store,
    pullRequest: input.pullRequest,
    now,
    send: async (pr) => {
      sent.push(clone(pr));
      if (input.send === "throw") throw new Error("send failed");
      return input.send === "true";
    },
  });
  return { result, sent, log, store: records };
}

const envOf = (object) => ({ ...object });

const nodeCalls = {
  truncateContent: discord.truncateContent,
  sanitizeSlackText: slack.sanitizeSlackText,
  outputTail: failure.outputTail,
  failedCheckLines: failure.failedCheckLines,
  reviewErrorLines: failure.reviewErrorLines,
  failureNextStepLines: failure.failureNextStepLines,
  reviewCompletionMessage: completion.reviewCompletionMessage,
  deliverCompletionNotice,
  optionalWebhookSecret: (name, env) => config.optionalWebhookSecret(name, envOf(env)),
  optionalDiscordWebhookUrl: (env) => config.optionalDiscordWebhookUrl(envOf(env)),
  postDiscordWebhook: withPosts((input, transport) => discord.postDiscordWebhook({ ...input, transport })),
  postSlackWebhook: withPosts((input, transport) => slack.postSlackWebhook({ ...input, transport })),
  notifyConcordia: withPosts((input, transport) => concordia.notifyConcordia({ ...input, transport })),
  notifyConcordiaChat: withPosts((input, transport) => concordia.notifyConcordiaChat({ ...input, transport })),
  notifyPullRequestLifecycle: withPosts((input, transport) => lifecycle.notifyPullRequestLifecycle({
    ...input, notify: (options) => concordia.notifyConcordiaChat({ ...options, transport }),
  })),
  notifyPullRequestLifecycleWebhook: withPosts((input, transport) => lifecycle.notifyPullRequestLifecycleWebhook({
    ...input, post: (options) => discord.postDiscordWebhook({ ...options, transport }),
  })),
  notifyReviewCompletion: withPosts((input, transport) => completion.notifyReviewCompletion({
    ...input, notify: (options) => concordia.notifyConcordia({ ...options, transport }),
  })),
  deliverRepositoryNotifications: withPosts((input, transport) => repositoryNotice.deliverRepositoryNotifications({
    targets: input.targets, text: input.text, release: input.release ?? {}, ...repositoryDeps(input, transport),
  })),
  notifyRepositoryEvent: withPosts((input, transport) => repositoryNotice.notifyRepositoryEvent({
    ...input.event, ...repositoryDeps(input, transport),
  })),
};

/** The completion notice's attempt is a random UUID on the Node side. */
function maskAttempts(value) {
  if (Array.isArray(value)) return value.map(maskAttempts);
  if (value && typeof value === "object") {
    return Object.fromEntries(Object.entries(value).map(([key, item]) =>
      [key, key === "attempt" && typeof item === "string" ? "<attempt>" : maskAttempts(item)]));
  }
  return value;
}

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return value === undefined ? {} : { value: clone(value) };
  } catch (error) {
    return { error: { name: error?.name ?? "Error", message: error?.message ?? String(error) } };
  }
}

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["review-tools"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native review-tools exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

// ---- fixtures ----

// Webhook URLs are built at run time so the source carries no webhook-shaped literal.
const discordUrl = ["https://discord.com", "api", "webhooks", "1234567890", "tok-EN_abc"].join("/");
const discordAppUrl = ["https://discordapp.com", "api", "webhooks", "42", "x"].join("/");
const slackUrl = ["https://hooks.slack.com", "services", "T000", "B000", "abcDEF"].join("/");
const OK = { answers: [{ status: 204 }] };
const longText = "あ".repeat(1990) + "😀".repeat(10) + "tail";
const mentions = "hi <!channel> and <!HERE> <@U123> <!everyone> <@@x>";

const basePr = {
  id: "lp-1",
  repository: "example/app",
  number: 12,
  title: "Add the export @everyone <@123>",
  headRef: "feature/export",
  baseRef: "main",
  status: "open",
  headSha: "a".repeat(40),
  jobId: "job-1",
  sessionId: "sess/1 ?",
};

const longOutput = Array.from({ length: 30 }, (_, i) => `line ${i} ${"x".repeat(i * 10)}`).join("\r\n") + "\n\n";
const hugeOutput = Array.from({ length: 15 }, (_, i) => `${i}:${"y".repeat(400)}`).join("\n");
const checks = [
  { name: "npm test", status: "failed", domain: "export", failed: 2, total: 10, exitCode: 1, runId: "r1", reason: "R".repeat(600), output: { text: longOutput } },
  { name: "lint", status: "error", exitCode: null, output: { text: "  \n" } },
  { status: "failed", failed: 1, total: Infinity, output: { text: "one", truncated: true } },
  { name: "huge", status: "failed", output: { text: hugeOutput } },
  { name: "ok", status: "passed" },
  { name: "x5", status: "weird" },
  { name: "e5", status: "error", exitCode: 0 },
  { name: "f6", status: "failed", reason: "" },
  { name: "f7", status: "failed" },
  null,
];
const behaviorCi = [
  { name: "behavior", kind: "behavior", status: "passed", domain: "export", passed: 3, failed: 0, durationMs: 1200, runId: "b1" },
];

const steps = [
  ["truncateContent", ["short"]],
  ["truncateContent", [longText]],
  ["truncateContent", ["x".repeat(2000)]],
  ["truncateContent", ["x".repeat(2001)]],
  ["truncateContent", ["abcdefghij", 8]],
  ["truncateContent", [null]],
  ["sanitizeSlackText", [mentions]],
  ["sanitizeSlackText", [undefined]],
  ["postDiscordWebhook", [{ url: discordUrl, text: "hello <@1>", ...OK }]],
  ["postDiscordWebhook", [{ url: ` ${discordAppUrl} `, text: longText, username: "Bot", answers: [{ status: 500 }] }]],
  ["postDiscordWebhook", [{ url: discordUrl, text: "x", answers: [{ fail: true }] }]],
  ["postDiscordWebhook", [{ url: "https://example.invalid/hook", text: "x", ...OK }]],
  ["postDiscordWebhook", [{ url: discordUrl, text: "", ...OK }]],
  ["postDiscordWebhook", [{ url: null, text: "x", ...OK }]],
  ["postSlackWebhook", [{ url: slackUrl, text: mentions, ...OK }]],
  ["postSlackWebhook", [{ url: slackUrl, text: "x", answers: [{ status: 302 }] }]],
  ["postSlackWebhook", [{ url: slackUrl + "?q=1", text: "x", ...OK }]],
  ["postSlackWebhook", [{ url: slackUrl, text: null, ...OK }]],
  ["notifyConcordia", [{ baseUrl: "http://127.0.0.1:7777/", sessionId: "s 1/é?", text: "done", ...OK }]],
  ["notifyConcordia", [{ baseUrl: "http://127.0.0.1:7777", sessionId: "s1", text: "", answers: [{ status: 404 }] }]],
  ["notifyConcordia", [{ baseUrl: "http://127.0.0.1:7777", sessionId: "", text: "x", ...OK }]],
  ["notifyConcordia", [{ baseUrl: "", sessionId: "s", text: "x", ...OK }]],
  ["notifyConcordia", [{ baseUrl: "http://h", sessionId: "s", text: "x", answers: [{ fail: true }] }]],
  ["notifyConcordiaChat", [{ baseUrl: "http://127.0.0.1:7777//", sessionId: "s1", text: "posted", ...OK }]],
  ["notifyConcordiaChat", [{ baseUrl: "http://h", sessionId: "s1", channel: "雑談", authorLabel: "R", text: "x", answers: [{ status: 299 }] }]],
  ["notifyConcordiaChat", [{ baseUrl: "http://h", sessionId: "s1", text: "", ...OK }]],
  ["notifyConcordiaChat", [{ baseUrl: "http://h", sessionId: null, text: "x", ...OK }]],
  ["notifyPullRequestLifecycle", [{ event: "created", pullRequest: basePr, baseUrl: "http://h", ...OK }]],
  ["notifyPullRequestLifecycle", [{ event: "merged", pullRequest: { ...basePr, noticeSessionId: "n-1", mergeCommitSha: "0123456789abcdef" }, baseUrl: "http://h", ...OK }]],
  ["notifyPullRequestLifecycle", [{ event: "closed", pullRequest: { ...basePr, sessionId: undefined }, baseUrl: "http://h", ...OK }]],
  ["notifyPullRequestLifecycle", [{ event: "created", pullRequest: basePr, baseUrl: null, ...OK }]],
  ["notifyPullRequestLifecycleWebhook", [{ event: "review_failed", pullRequest: { ...basePr, reasons: ["a", "b"] }, url: discordUrl, ...OK }]],
  ["notifyPullRequestLifecycleWebhook", [{ event: "created", pullRequest: null, url: discordUrl, ...OK }]],
  ["notifyPullRequestLifecycleWebhook", [{ event: "created", pullRequest: basePr, url: "", ...OK }]],
  ["notifyPullRequestLifecycleWebhook", [{ event: "created", pullRequest: basePr, url: slackUrl, ...OK }]],
  ["deliverRepositoryNotifications", [{
    targets: ["discord:team", "slack:ops", "concordia", "bogus", "discord:missing", "slack:bad name", "discord:boom", 7],
    text: "released",
    secrets: { "webhook.team": discordUrl, "webhook.ops": slackUrl, "webhook.boom": { throw: true } },
    concordiaUrl: "http://127.0.0.1:7777/",
    release: { repository: "example/app", tag: "v1.0.0" },
    answers: [{ status: 204 }, { status: 200 }, { status: 202 }],
  }]],
  ["deliverRepositoryNotifications", [{ targets: ["concordia"], text: "x", ...OK }]],
  ["deliverRepositoryNotifications", [{ targets: ["concordia", "discord:team"], text: "x", concordiaUrl: "http://h", secrets: { "webhook.team": discordUrl }, answers: [{ fail: true }, { status: 400 }] }]],
  ["deliverRepositoryNotifications", [{ targets: null, text: "x", ...OK }]],
  ["notifyRepositoryEvent", [{
    event: {
      repository: { repository: "example/app", notify: { release: ["concordia", "discord:team"], merged: ["concordia", "slack:ops"] } },
      event: "release", text: "v2", kind: "minor", tag: "v2.0.0", previousTag: "v1.0.0", version: "2.0.0",
      title: "Two", notice: "n", releaseUrl: "https://example.invalid/r", publishedAt: "2026-12-01T00:00:00.000Z",
    },
    secrets: { "webhook.team": discordUrl, "webhook.ops": slackUrl },
    concordiaUrl: "http://127.0.0.1:7777",
    answers: [{ status: 200 }, { status: 204 }],
  }]],
  ["notifyRepositoryEvent", [{
    event: { repository: { repository: "example/app", notify: { merged: ["concordia", "slack:ops"] } }, event: "merged", text: "merged!" },
    secrets: { "webhook.ops": slackUrl }, concordiaUrl: "http://h", ...OK,
  }]],
  ["notifyRepositoryEvent", [{ event: { repository: { notify: { merged: [] } }, event: "merged", text: "x" }, ...OK }]],
  ["notifyRepositoryEvent", [{ event: { repository: null, event: "release", text: "x" }, ...OK }]],
  ["notifyRepositoryEvent", [{ event: { repository: { notify: { release: "concordia" } }, event: "release", text: "x" }, ...OK }]],
  ["outputTail", [{ text: longOutput }]],
  ["outputTail", [{ text: hugeOutput }]],
  ["outputTail", [{ text: "a\nb", truncated: true }]],
  ["outputTail", [{ text: "   \n " }]],
  ["outputTail", [{ text: 5 }]],
  ["outputTail", [null]],
  ["failedCheckLines", [checks]],
  ["failedCheckLines", [checks.slice(0, 3)]],
  ["failedCheckLines", [[{ name: "ok", status: "passed" }]]],
  ["failedCheckLines", ["nope"]],
  ["reviewErrorLines", [null]],
  ["reviewErrorLines", ["  "]],
  ["reviewErrorLines", ["git fetch failed"]],
  ["reviewErrorLines", ["first\r\nsecond\nthird"]],
  ["reviewErrorLines", ["E".repeat(2100)]],
  ["reviewErrorLines", [42]],
  ["failureNextStepLines", [{ hasFailedChecks: true }]],
  ["failureNextStepLines", [{ hasFailedChecks: false }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "test_ok", ci: behaviorCi }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "test_ok", status: "merged", mergeCommitSha: "0123456789abcdef", releaseTag: "v1", releaseUrl: "https://example.invalid/r", advisories: ["a1"], humanQuestion: "どう?" }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "test_ok", status: "merged" }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "failed", error: "worker died\nat line 2", ci: checks }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "failed" }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "action_required", reasons: ["r1", "r2", "r3", "r4", "r5", "r6", "r7"], advisories: ["a1", "a2", "a3", "a4", "a5", "a6"], ci: checks.slice(0, 2) }]],
  ["reviewCompletionMessage", [{ ...basePr, checkStatus: "action_required" }]],
  ["notifyReviewCompletion", [{ pullRequest: { ...basePr, checkStatus: "test_ok" }, baseUrl: "http://127.0.0.1:7777", ...OK }]],
  ["notifyReviewCompletion", [{ pullRequest: { ...basePr, noticeSessionId: "n-2", checkStatus: "failed" }, baseUrl: "http://h", answers: [{ status: 500 }] }]],
  ["notifyReviewCompletion", [{ pullRequest: { ...basePr, sessionId: null }, baseUrl: "http://h", ...OK }]],
  ["notifyReviewCompletion", [{ pullRequest: basePr, baseUrl: "", ...OK }]],
];

const finished = { ...basePr, checkStatus: "test_ok", status: "open" };
for (const send of ["true", "false", "throw"]) {
  steps.push(["deliverCompletionNotice", [{ records: { "lp-1": finished }, pullRequest: finished, send }]]);
}
const sentKey = {
  ...finished,
  completionNotice: { key: "will-be-replaced", attempt: "old", state: "accepted" },
};
steps.push(
  // Already delivered for this attempt: the claim keeps the record as it is and sends nothing.
  ["deliverCompletionNotice", [{ records: { "lp-1": "same" }, pullRequest: finished, send: "true" }]],
  // The stored PR moved on (another head): nothing is claimed.
  ["deliverCompletionNotice", [{ records: { "lp-1": { ...finished, headSha: "b".repeat(40) } }, pullRequest: finished, send: "true" }]],
  ["deliverCompletionNotice", [{ records: { "lp-1": sentKey }, pullRequest: finished, send: "true" }]],
  ["deliverCompletionNotice", [{ records: {}, pullRequest: finished, send: "true" }]],
);

// ---- run ----

function diffPaths(a, b, path = "", out = []) {
  if (out.length > 8) return out;
  if (JSON.stringify(a) === JSON.stringify(b)) return out;
  if (a && b && typeof a === "object" && typeof b === "object" && Array.isArray(a) === Array.isArray(b)) {
    const keys = [...new Set([...Object.keys(a), ...Object.keys(b)])];
    for (const key of keys) diffPaths(a[key], b[key], `${path}.${key}`, out);
    return out;
  }
  const short = (v) => { const t = JSON.stringify(v); return t === undefined ? "undefined" : t.length > 300 ? `${t.slice(0, 300)}…` : t; };
  out.push(`  ${path}\n    node:   ${short(a)}\n    native: ${short(b)}`);
  return out;
}

// The "already delivered" case needs the real key, which only Node can compute here.
async function prepare(name, callArgs) {
  if (name === "deliverCompletionNotice" && callArgs[0].records["lp-1"] === "same") {
    const first = await deliverCompletionNotice({ records: { "lp-1": finished }, pullRequest: finished, send: "true" });
    callArgs[0].records["lp-1"] = first.store["lp-1"];
  }
  return callArgs;
}

// The webhook settings: a temporary config written by Node's writeWebhookSecret.
const configDir = mkdtempSync(join(tmpdir(), "revisor-notice-parity-"));
const configEnv = { REVISOR_CONFIG_PATH: join(configDir, "revisor.config.json") };
config.writeWebhookSecret("webhook.team", discordUrl, configEnv);
config.writeWebhookSecret("webhook.ops", slackUrl, configEnv);
const legacyDir = mkdtempSync(join(tmpdir(), "revisor-notice-parity-"));
const legacyEnv = { REVISOR_CONFIG_PATH: join(legacyDir, "revisor.config.json") };
config.writeWebhookSecret("webhook.seed", discordUrl, legacyEnv);
{
  // An installation from before per-repository targets kept only discordWebhookUrl.
  const { readFileSync } = await import("node:fs");
  const stored = JSON.parse(readFileSync(legacyEnv.REVISOR_CONFIG_PATH, "utf8"));
  stored.secrets.discordWebhookUrl = stored.secrets["webhook.seed"];
  delete stored.secrets["webhook.seed"];
  writeFileSync(legacyEnv.REVISOR_CONFIG_PATH, JSON.stringify(stored, null, 2));
}
const brokenDir = mkdtempSync(join(tmpdir(), "revisor-notice-parity-"));
const brokenEnv = { REVISOR_CONFIG_PATH: join(brokenDir, "revisor.config.json") };
config.writeWebhookSecret("webhook.team", discordUrl, brokenEnv);
writeFileSync(join(brokenDir, "revisor.config.key"), `${"Z".repeat(43)}\n`);
steps.push(
  ["optionalWebhookSecret", ["webhook.team", configEnv]],
  ["optionalWebhookSecret", ["webhook.ops", configEnv]],
  ["optionalWebhookSecret", ["webhook.none", configEnv]],
  ["optionalWebhookSecret", ["webhook.discord", configEnv]],
  ["optionalWebhookSecret", ["webhook.discord", legacyEnv]],
  ["optionalWebhookSecret", ["webhook.team", legacyEnv]],
  ["optionalWebhookSecret", ["team", configEnv]],
  ["optionalWebhookSecret", ["webhook.bad name", configEnv]],
  ["optionalWebhookSecret", ["webhook.team", brokenEnv]],
  ["optionalDiscordWebhookUrl", [configEnv]],
  ["optionalDiscordWebhookUrl", [legacyEnv]],
  ["optionalDiscordWebhookUrl", [brokenEnv]],
);

const native = new NativeSide();
const failures = [];
const dumps = [];
let passed = 0;
try {
  for (const [name, rawArgs] of steps) {
    const callArgs = await prepare(name, clone(rawArgs));
    const node = maskAttempts(await nodeCall(name, clone(callArgs)));
    const nat = maskAttempts(await native.call(name, clone(callArgs)));
    const label = `${name} ${JSON.stringify(callArgs).slice(0, 100)}`;
    if (show) console.log(`${label}\n  node:   ${JSON.stringify(node)}\n  native: ${JSON.stringify(nat)}`);
    if (JSON.stringify(node) === JSON.stringify(nat)) passed += 1;
    else {
      dumps.push({ name, args: callArgs, node, native: nat });
      failures.push(`${label}\n${diffPaths(node, nat).slice(0, 6).join("\n")}`);
    }
  }
} finally {
  native.close();
  for (const dir of [configDir, legacyDir, brokenDir]) rmSync(dir, { recursive: true, force: true });
}
for (const failure of failures) console.error(`FAIL ${failure}`);
if (process.env.PARITY_DUMP) writeFileSync(process.env.PARITY_DUMP, JSON.stringify(dumps, null, 1));
console.log(`notice parity: ${passed}/${steps.length} steps match`);
process.exit(failures.length === 0 ? 0 : 1);
