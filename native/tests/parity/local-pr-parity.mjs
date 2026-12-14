#!/usr/bin/env node
// Stage 5e parity for the write paths of LocalPrService (src/local-pr-service.mjs): registering a
// repository, submitting, re-reviewing, promoting, closing and recovering local PRs, the merge with
// its board projection, the auto-merge sweep, autoMergeIfEligible, the push-guard installation and
// appendSourceLinks.
//
// One Git fixture (fixed commit dates, so both copies have the same SHAs) is copied twice. The Node
// side builds the real LocalPrService over one copy, the native side drives `revisor-native
// local-pr` over the other. Both use real state and job stores, the real persistent queue and its
// reporter, and the same scripted fakes for the merge, the merge repository, the base probe, the
// checkout sync and every notifier; each fake call is recorded and compared too. Root paths compare
// as <root>, wall-clock times as <time>.
//
//   node native/tests/parity/local-pr-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-local-pr-parity-"));
Object.assign(process.env, {
  HOME: join(work, "home"),
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
});
mkdirSync(process.env.HOME, { recursive: true });

const { LocalPrService } = await load("src/local-pr-service.mjs");
const { LocalPrStore } = await load("src/state-store.mjs");
const { JobStore } = await load("src/job-store.mjs");
const { LocalPrReporter } = await load("src/local-reporter.mjs");
const { PersistentPrReviewQueue } = await load("src/persistent-queue.mjs");
const { PublicationCoordinator } = await load("src/publication-coordinator.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const { readSettings } = await load("src/config.mjs");
const { prepareRegisteredVersionFile } = await load("src/local-version.mjs");
const { appendSourceLinks } = await load("src/source-links.mjs");
const pushGuard = await load("src/push-guard.mjs");
const { MergeConflictError, StaleReviewError, RevisorError } = await load("src/errors.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

function sh(cwd, ...gitArgs) {
  const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
  if (result.status !== 0) throw new Error(`fixture git ${gitArgs.join(" ")}: ${result.stderr}`);
  return result.stdout.trim();
}
function write(path, text) {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, text);
}
function commit(cwd, message, files) {
  for (const [path, text] of Object.entries(files)) write(join(cwd, path), text);
  sh(cwd, "add", "--all");
  sh(cwd, "commit", "-q", "-m", message);
  return sh(cwd, "rev-parse", "HEAD");
}

// ---- the fixture: one registered checkout with feature branches ----

const fixture = join(work, "fixture");
const repo = join(fixture, "repo");
mkdirSync(repo, { recursive: true });
sh(repo, "init", "-q", "-b", "main");
commit(repo, "initial", { "README.md": "# Example\n", ".revisor-version": "0.1.0\n" });
for (const name of ["one", "two", "three", "four", "five", "six", "seven", "eight"]) {
  sh(repo, "checkout", "-q", "-b", `feature/${name}`, "main");
  commit(repo, `feat: ${name}`, { [`src/${name}.js`]: `export const ${name} = "${name}";\n` });
}
sh(repo, "checkout", "-q", "-b", "feature/version", "main");
commit(repo, "chore: version", { ".revisor-version": "9.9.9\n" });
sh(repo, "checkout", "-q", "main");
mkdirSync(join(fixture, "merge"), { recursive: true });
mkdirSync(join(fixture, "state"), { recursive: true });

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) cpSync(fixture, root, { recursive: true });

const baseSettings = { ...readSettings({ REVISOR_CONFIG_PATH: join(work, "absent-config.json") }), fastLaneSlots: 0 };
const childEnv = {
  PATH: process.env.PATH,
  HOME: process.env.HOME,
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
};

// ---- the native side ----

class NativeSide {
  constructor(root) {
    this.child = spawn(bin, ["local-pr"], { stdio: ["pipe", "pipe", "inherit"], env: childEnv });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
    this.child.stdin.write(`${JSON.stringify({ env: childEnv, statePath: join(root, "state", "revisor.db"), settings: baseSettings })}\n`);
  }
  async ready() {
    const { value } = await this.lines.next();
    if (!JSON.parse(value).ready) throw new Error("revisor-native local-pr did not start");
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native local-pr exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

// ---- the Node side, the twin of native/src/tools/local_pr_runner.cpp ----

function nodeSide(root) {
  const statePath = join(root, "state", "revisor.db");
  let clock = 0;
  const tick = () => new Date(Date.UTC(2026, 11, 1, 0, ++clock, 0)).toISOString();
  let storeIds = 0;
  let jobIds = 0;
  const state = new LocalPrStore({
    path: statePath, database: resolveDbTarget({}), legacyPath: `${statePath}.state.json`, now: tick,
    createId: () => `pr-${++storeIds}`,
  });
  const jobs = new JobStore({
    path: statePath, database: resolveDbTarget({}), legacyPath: `${statePath}.jobs.json`, now: tick,
    createId: () => `job-${++jobIds}`,
  });
  let settings = baseSettings;
  let config = {};
  let records = [];
  const record = (fake, detail) => records.push({ fake, detail: JSON.parse(JSON.stringify(detail)) });
  const throwConfigured = (spec) => {
    if (spec.name === "MergeConflictError") throw new MergeConflictError(spec.message, { conflictedPaths: spec.conflictedPaths ?? [] });
    if (spec.name === "StaleReviewError") throw new StaleReviewError(spec.message, { headSha: spec.headSha ?? null });
    if (spec.name === "RevisorError") throw new RevisorError(spec.message);
    throw new Error(spec.message);
  };
  const reporter = new LocalPrReporter(state, { now: tick });
  const queue = new PersistentPrReviewQueue({
    jobs, reporter, startWorker: async () => record("startWorker", {}), cwd: root, env: childEnv,
  });
  const probe = async ({ mergeRepository, baseRef, headSha }) => {
    record("probeMergeability", { rootPath: mergeRepository.rootPath, baseRef, headSha });
    if (config.probe === "throw") throw new Error("probe failed");
    return config.probe === undefined ? null : config.probe;
  };
  const coordinator = new PublicationCoordinator();
  const build = () => new LocalPrService({
    store: state,
    queue,
    jobs,
    guardNeedsInstall: async ({ repoPath, cliPath, statePath: path }) => {
      record("guardNeedsInstall", { repoPath, cliPath, statePath: path });
      return Boolean(config.needsInstall);
    },
    installGuard: async ({ repoPath }) => {
      record("installGuard", { repoPath });
      return `${repoPath}/.git/revisor-hooks/pre-push`;
    },
    merge: async (call) => {
      record("merge", {
        repository: call.repository,
        pullRequestId: call.pullRequest.id,
        checkStatus: call.pullRequest.checkStatus ?? null,
        allowSystemFailureOverride: call.allowSystemFailureOverride === true,
        autoMerge: call.autoMerge === true,
        deferPush: call.deferPush === true,
        bypass: call.bypass ?? null,
      });
      if (config.merge?.error) throwConfigured(config.merge.error);
      return config.merge?.result === undefined ? "f".repeat(40) : config.merge.result;
    },
    prepareMerge: async ({ repository, pullRequest, statePath: path }) => {
      record("prepareMerge", { repository: repository.repository, pullRequestId: pullRequest.id, statePath: path });
      if (config.prepareMergeError) throw new Error(String(config.prepareMergeError));
      return { repository: repository.repository, rootPath: config.mergeRoot };
    },
    refreshReviewBase: async ({ repository, baseRef }) => {
      record("refreshReviewBase", { rootPath: repository.rootPath, baseRef: baseRef ?? null });
    },
    probeMergeability: config.probe === "none" ? null : probe,
    logMergeFailure: ({ error, pullRequest, mergeRootPath }) => {
      record("logMergeFailure", {
        name: error?.name ?? "Error", message: error?.message ?? String(error), pullRequestId: pullRequest.id, mergeRootPath,
      });
    },
    syncCheckout: async ({ sourceRootPath, mergeRootPath, baseRef }) => {
      record("syncCheckout", { sourceRootPath, mergeRootPath, baseRef });
      return config.sync ?? { synced: true };
    },
    inspectCheckout: async ({ repoPath, baseRef, mergeCommitSha }) => {
      record("inspectCheckout", { repoPath, baseRef, mergeCommitSha });
      if (config.inspect?.throw) throw new Error(String(config.inspect.throw));
      return config.inspect ?? { state: "in_sync" };
    },
    prepareVersionFile: prepareRegisteredVersionFile,
    cliPath: "/opt/revisor/cli",
    env: childEnv,
    loadSettings: () => settings,
    log: (event, detail, options) => record("log", { event, detail, level: options?.level ?? "info" }),
    notifyLifecycle: async (event, pullRequest) => {
      record("notifyLifecycle", { event, pullRequestId: pullRequest.id });
      if (config.notifyLifecycleThrows) throw new Error("notify failed");
    },
    notifyRisk: async (event, pullRequest) => {
      record("notifyRisk", { event, pullRequestId: pullRequest.id });
      return "sent";
    },
    notifyReviewRestart: async (pullRequest, reason) => {
      record("notifyReviewRestart", { pullRequestId: pullRequest.id, reason });
    },
    publicationCoordinator: coordinator,
  });
  let service = build();
  const withStderr = async (run) => {
    const original = process.stderr.write;
    process.stderr.write = (text) => { record("stderr", { text: String(text) }); return true; };
    try { return await run(); } finally { process.stderr.write = original; }
  };
  const calls = {
    configure: (value) => { config = value ?? {}; service = build(); return true; },
    settings: (value) => { settings = value; return true; },
    drain: () => { const out = records; records = []; return out; },
    registerRepository: (registration) => service.registerRepository(registration),
    updateRepositoryNotify: (repository, notify) => service.updateRepositoryNotify(repository, notify),
    submitPullRequest: (submission) => service.submitPullRequest(submission),
    retryPullRequest: (id, options) => service.retryPullRequest(id, options),
    promotePullRequest: (id, options) => service.promotePullRequest(id, options),
    closePullRequest: (id, options) => service.closePullRequest(id, options),
    recoverInterruptedReviews: () => service.recoverInterruptedReviews(),
    mergePullRequest: (id, options) => withStderr(() => service.mergePullRequest(id, options)),
    sweepAutoMerge: () => withStderr(() => service.sweepAutoMerge()),
    autoMergeIfEligible: (id) => withStderr(() => service.autoMergeIfEligible(id)),
    "store.getPullRequest": (id) => state.getPullRequest(id),
    "store.updatePullRequest": (id, patch) => state.updatePullRequest(id, patch),
    "store.listPullRequests": () => state.listPullRequests(),
    "store.getRepository": (repository) => state.getRepository(repository),
    "jobs.list": () => jobs.list(),
    "jobs.settle": (id, status, error) => jobs.settle(id, { status, error: error ?? null }),
    pushGuardNeedsInstall: (spec) => pushGuard.pushGuardNeedsInstall(spec),
    installPushGuard: (spec) => pushGuard.installPushGuard(spec),
    appendSourceLinks: (body, links) => appendSourceLinks(body, links),
  };
  return {
    async call(name, callArgs) {
      try {
        const value = await calls[name](...callArgs);
        return { value: value === undefined ? { $undefined: true } : JSON.parse(JSON.stringify(value)) };
      } catch (error) {
        return { error: { name: error?.name ?? "Error", message: error?.message ?? String(error) } };
      }
    },
    close() { jobs.close?.(); state.close?.(); },
  };
}

// ---- steps ----

const ROOT = "$root";
const fill = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
const mask = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(root, "<root>")
  .replace(/\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z/g, (time) => (time.startsWith("2026-12-01T") ? time : "<time>")));

const NAME = "Example/Widget";
const register = (extra = {}) => ({ repository: NAME, rootPath: `${ROOT}/repo`, baseRef: "main", testCases: [{ name: "unit", command: "npm test" }], ...extra });
const submit = (headRef, extra = {}) => ({ repository: NAME, headRef, title: `Land ${headRef}`, body: "本文", author: "example", ...extra });
const configure = (value = {}) => ["configure", [{ mergeRoot: `${ROOT}/merge`, ...value }]];
const settings = (extra = {}) => ["settings", [{ ...baseSettings, ...extra }]];
const drain = ["drain", []];
const get = (id) => ["store.getPullRequest", [id]];
const patch = (id, value) => ["store.updatePullRequest", [id, value]];
// The review job of a PR still marked queued: settled as a worker would after a crash.
const settleJobOf = (id) => ({ call: async (side) => {
  const listed = await side.call("jobs.list", []);
  const job = (listed.value ?? []).find((entry) => entry.localPrId === id && (entry.status === "queued" || entry.status === "running"));
  return ["jobs.settle", [job?.id ?? "job-none", "failed", null]];
} });
// A reviewed PR the auto-merge decision can accept: the reviewed head, the stages and a low risk.
const eligible = (id) => ({ call: async (side) => {
  const pr = (await side.call("store.getPullRequest", [id])).value;
  return ["store.updatePullRequest", [id, { checkStatus: "test_ok", mergeError: null, reasons: [], reviewedHeadSha: pr?.headSha ?? null,
    mergeRisk: { score: 10, band: "low", factors: [] } }]];
} });
const conflict = { name: "MergeConflictError", message: "Squashing onto main conflicts in README.md", conflictedPaths: ["README.md"] };
const stale = (headSha = null) => ({ name: "StaleReviewError", message: "The reviewed content changed.", headSha });

const steps = [
  configure(),
  // registerRepository
  ["registerRepository", [register({ rootPath: `${ROOT}/missing` })]],
  ["registerRepository", [register({ rootPath: `${ROOT}/repo/src` })]],
  ["registerRepository", [register({ baseRef: "trunk" })]],
  ["registerRepository", [register()]],
  drain,
  configure({ needsInstall: true }),
  ["registerRepository", [register({ notify: { merged: ["concordia"] } })]],
  drain,
  ["updateRepositoryNotify", [NAME, { merged: ["concordia"], needs_human: ["discord"] }]],
  ["updateRepositoryNotify", ["Example/Absent", { merged: [] }]],
  ["store.getRepository", [NAME]],
  configure(),

  // submitPullRequest
  ["submitPullRequest", [submit("feature/one", { repository: "Example/Absent" })]],
  ["submitPullRequest", [submit("feature/one", { baseRef: "develop" })]],
  ["submitPullRequest", [submit("feature/one", { reviewLane: "fast" })]],
  ["submitPullRequest", [submit("feature/missing")]],
  ["submitPullRequest", [submit("feature/version")]],
  ["submitPullRequest", [submit("feature/one", { sourceLinks: [{ url: "https://example.invalid/issue/1", label: "Issue 1" }] })]],
  drain,
  ["jobs.list", []],
  // The same head again: the in-flight PR takes the session and the new link.
  ["submitPullRequest", [submit("feature/one", { sessionId: "session-1",
    sourceLinks: [{ url: "https://example.invalid/issue/1", label: "Issue 1" }, { url: "https://example.invalid/doc", label: "Doc" }] })]],
  drain,
  configure({ probe: { status: "conflict", reason: "feature/two conflicts with main in README.md" } }),
  ["submitPullRequest", [submit("feature/two")]],
  drain,
  configure({ probe: "throw" }),
  ["submitPullRequest", [submit("feature/three")]],
  drain,
  configure({ probe: "none", prepareMergeError: "merge repository is busy" }),
  ["submitPullRequest", [submit("feature/four")]],
  drain,
  configure({ notifyLifecycleThrows: true }),
  settings({ fastLaneSlots: 1 }),
  ["submitPullRequest", [submit("feature/five", { reviewLane: "fast", sessionId: "session-5" })]],
  drain,
  configure(),
  // The same head again with the fast lane: the standard PR is promoted.
  ["submitPullRequest", [submit("feature/one", { reviewLane: "fast", sessionId: "session-1" })]],
  drain,

  // promotePullRequest (pr-2 is feature/one, pr-3 two, pr-4 three, pr-5 four, pr-6 five, pr-7 six)
  ["promotePullRequest", ["pr-99", {}]],
  ["promotePullRequest", ["pr-3", {}]],
  ["submitPullRequest", [submit("feature/six", { sessionId: "session-6" })]],
  ["promotePullRequest", ["pr-7", { sessionId: "session-x" }]],
  settings({ fastLaneSlots: 0 }),
  ["promotePullRequest", ["pr-7", { sessionId: "session-6" }]],
  settings({ fastLaneSlots: 1 }),
  ["promotePullRequest", ["pr-7", { sessionId: "session-6" }]],
  ["promotePullRequest", ["pr-7", {}]],
  drain,
  ["jobs.list", []],

  // retryPullRequest
  ["retryPullRequest", ["pr-99", {}]],
  ["retryPullRequest", ["pr-2", {}]],
  ["retryPullRequest", ["pr-2", { fastLane: "yes" }]],
  ["retryPullRequest", ["pr-2", { force: 1 }]],
  ["retryPullRequest", ["pr-3", { noticeSessionId: "session-3" }]],
  drain,
  ["retryPullRequest", ["pr-2", { force: true }]],
  drain,
  ["jobs.list", []],
  settings({ fastLaneSlots: 0 }),
  ["retryPullRequest", ["pr-5", { fastLane: true }]],
  settings({ fastLaneSlots: 1 }),
  ["retryPullRequest", ["pr-5", { fastLane: true }]],
  drain,
  get("pr-5"),

  // closePullRequest
  ["closePullRequest", ["pr-2", {}]],
  ["closePullRequest", ["pr-2", { reason: "   " }]],
  ["closePullRequest", ["pr-99", { reason: "gone" }]],
  ["closePullRequest", ["pr-2", { reason: "superseded" }]],
  patch("pr-4", { checkStatus: "action_required" }),
  ["closePullRequest", ["pr-4", { reason: "  landed another way  " }]],
  ["closePullRequest", ["pr-4", { reason: "again" }]],
  ["mergePullRequest", ["pr-4", {}]],
  drain,

  // recoverInterruptedReviews: a queued PR whose job was settled, a running PR whose branch is gone
  // and a running PR with no job at all.
  settleJobOf("pr-6"),
  patch("pr-4", { status: "open", checkStatus: "running", headRef: "feature/gone" }),
  ["submitPullRequest", [submit("feature/seven")]],
  settleJobOf("pr-8"),
  patch("pr-8", { checkStatus: "running" }),
  drain,
  ["recoverInterruptedReviews", []],
  drain,
  ["store.listPullRequests", []],

  // mergePullRequest
  ["mergePullRequest", ["pr-99", {}]],
  ["mergePullRequest", ["pr-4", { bypass: { reason: "  " } }]],
  patch("pr-6", { checkStatus: "test_ok" }),
  ["mergePullRequest", ["pr-6", {}]],
  drain,
  ["jobs.list", []],
  ["mergePullRequest", ["pr-6", {}]],
  // A bypass merge, deferred, with a checkout that did not follow.
  configure({
    merge: { result: { mergeCommitSha: "e".repeat(40), publication: "deferred", deferredReason: "GitHub is unreachable", releaseTag: "v0.2.0" } },
    sync: { synced: false, reason: "the worktree has local changes" },
    inspect: { state: "diverged", detail: "local main has 1 commit Revisor did not make", baseSha: "c".repeat(40) },
  }),
  ["mergePullRequest", ["pr-7", { bypass: { reason: "  Revisor is down  ", actor: "ops" }, deferPush: true }]],
  drain,
  get("pr-7"),
  ["jobs.list", []],
  // Published with a release, a risky PR, an inspection that fails.
  configure({
    merge: { result: { mergeCommitSha: "d".repeat(40), releaseTag: "v0.3.0", releaseUrl: "https://example.invalid/releases/v0.3.0" } },
    sync: { synced: false, reason: "already up to date" },
    inspect: { throw: "git rev-parse failed: token=abc123" },
  }),
  patch("pr-5", { checkStatus: "test_ok", mergeRisk: { score: 75, band: "high", factors: [] } }),
  ["mergePullRequest", ["pr-5", { humanApproved: false }]],
  drain,
  get("pr-5"),
  // A conflict after a completed review.
  ["submitPullRequest", [submit("feature/eight")]],
  configure({ merge: { error: conflict } }),
  { call: async (side) => {
    const pr = (await side.call("store.getPullRequest", ["pr-9"])).value;
    return ["store.updatePullRequest", ["pr-9", { checkStatus: "test_ok", reviewedHeadSha: pr?.headSha ?? null,
      reviewStages: { headSha: pr?.headSha ?? null, completed: ["review", "tests"] } }]];
  } },
  ["mergePullRequest", ["pr-9", {}]],
  drain,
  get("pr-9"),
  // Stale reviews: two re-reviews at the same head, then the hold.
  configure({ merge: { error: stale() } }),
  settleJobOf("pr-2"),
  ["mergePullRequest", ["pr-2", {}]],
  drain,
  settleJobOf("pr-2"),
  ["mergePullRequest", ["pr-2", {}]],
  settleJobOf("pr-2"),
  ["mergePullRequest", ["pr-2", {}]],
  drain,
  get("pr-2"),
  // A stale review while the re-review cannot be queued (its job is still active).
  ["mergePullRequest", ["pr-8", {}]],
  // A generic failure: the board keeps a redacted message.
  configure({ merge: { error: { name: "Error", message: "push rejected: https://user:secret@example.invalid/repo.git" } } }),
  ["mergePullRequest", ["pr-3", {}]],
  drain,
  get("pr-3"),

  // sweepAutoMerge and autoMergeIfEligible
  configure(),
  ["sweepAutoMerge", []],
  settings({ fastLaneSlots: 1, autoMergeEnabled: true }),
  patch("pr-3", { checkStatus: "test_ok", mergeError: null }),
  ["sweepAutoMerge", []],
  drain,
  eligible("pr-3"),
  eligible("pr-8"),
  ["sweepAutoMerge", []],
  drain,
  get("pr-3"),
  get("pr-8"),
  ["autoMergeIfEligible", ["pr-99"]],
  settings({ fastLaneSlots: 1, autoMergeEnabled: false }),
  ["autoMergeIfEligible", ["pr-9"]],
  settings({ fastLaneSlots: 1, autoMergeEnabled: true }),
  ["autoMergeIfEligible", ["pr-9"]],
  // pr-2 is held after the stale reviews; marked reviewed again it is a candidate.
  configure({ merge: { error: { name: "Error", message: "squash failed" } } }),
  eligible("pr-2"),
  ["autoMergeIfEligible", ["pr-2"]],
  configure({ merge: { error: conflict } }),
  eligible("pr-2"),
  ["autoMergeIfEligible", ["pr-2"]],
  get("pr-2"),
  configure(),
  eligible("pr-2"),
  patch("pr-2", { mergeRisk: { score: 75, band: "high", factors: [] } }),
  ["autoMergeIfEligible", ["pr-2"]],
  configure(),
  eligible("pr-2"),
  ["autoMergeIfEligible", ["pr-2"]],
  drain,
  ["store.listPullRequests", []],
  ["jobs.list", []],

  // The push guard, for real, with and without a Node runtime.
  ["pushGuardNeedsInstall", [{ repoPath: `${ROOT}/repo`, cliPath: "/opt/revisor/cli.mjs", statePath: `${ROOT}/state/revisor.db`, nodePath: "/usr/bin/node" }]],
  ["installPushGuard", [{ repoPath: `${ROOT}/repo`, cliPath: "/opt/revisor/cli.mjs", statePath: `${ROOT}/state/revisor.db`, nodePath: "/usr/bin/node" }]],
  { file: (root) => `${root}/repo/.git/revisor-hooks/pre-push` },
  { git: (root) => [`${root}/repo`, "config", "--local", "core.hooksPath"] },
  ["pushGuardNeedsInstall", [{ repoPath: `${ROOT}/repo`, cliPath: "/opt/revisor/cli.mjs", statePath: `${ROOT}/state/revisor.db`, nodePath: "/usr/bin/node" }]],
  ["pushGuardNeedsInstall", [{ repoPath: `${ROOT}/repo`, cliPath: "/opt/revisor/other.mjs", statePath: `${ROOT}/state/revisor.db`, nodePath: "/usr/bin/node" }]],

  // appendSourceLinks
  ["appendSourceLinks", ["本文", []]],
  ["appendSourceLinks", ["", [{ url: "https://example.invalid/a", label: "A" }]]],
  ["appendSourceLinks", ["本文\n", [{ url: "https://example.invalid/a" }, { url: "https://example.invalid/b", label: "B" }]]],
  ["appendSourceLinks", [null, null]],
];

const nodeSides = { node: nodeSide(sides.node) };
const native = new NativeSide(sides.native);
await native.ready();
const runners = { node: nodeSides.node, native };
let passed = 0;
const failures = [];

for (const [index, step] of steps.entries()) {
  const outcomes = {};
  let label = "step";
  for (const [side, root] of Object.entries(sides)) {
    let outcome;
    if (!Array.isArray(step) && step.git) {
      const [cwd, ...gitArgs] = step.git(root);
      label = `git ${gitArgs[0]}`;
      const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
      outcome = { status: result.status, stdout: result.stdout };
    } else if (!Array.isArray(step) && step.file) {
      const path = step.file(root);
      label = "file";
      outcome = existsSync(path) ? { text: readFileSync(path, "utf8") } : { missing: true };
    } else {
      const [name, callArgs] = Array.isArray(step) ? step : await step.call(runners[side]);
      label = name;
      outcome = await runners[side].call(name, fill(callArgs, root));
    }
    outcomes[side] = mask(outcome, root);
  }
  const same = JSON.stringify(outcomes.node) === JSON.stringify(outcomes.native);
  if (same) passed += 1;
  else failures.push({ index, label, node: outcomes.node, native: outcomes.native });
  if (show) console.log(`${same ? "ok  " : "DIFF"} #${index} ${label} ${JSON.stringify(outcomes.node).slice(0, Number(process.env.PARITY_WIDTH ?? 240))}`);
}
native.close();
nodeSides.node.close();

const total = passed + failures.length;
for (const failure of failures) {
  console.error(`DIFF #${failure.index} ${failure.label}\n  node:   ${JSON.stringify(failure.node)}\n  native: ${JSON.stringify(failure.native)}`);
}
console.log(`local-pr parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
