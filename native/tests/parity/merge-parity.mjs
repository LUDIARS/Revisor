#!/usr/bin/env node
// Stage 5e parity for the merge path: builds one fixture (a registered checkout with fixed commit
// dates, so both sides get the same SHAs), copies it twice, then makes the same calls on
// src/merge-repository.mjs (one copy) and on `revisor-native merge` (the other), and compares values,
// errors and the Git state they leave. Each side's root path compares as <root>.
//
//   node native/tests/parity/merge-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { cpSync, mkdirSync, mkdtempSync, readdirSync, rmSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "./lines.mjs";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-merge-parity-"));
// Hermetic Git: no user or system config, fixed identities and dates (the same SHAs on both sides).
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

const mergeRepository = await load("src/merge-repository.mjs");
const publicationState = await load("src/publication-state.mjs");
const pendingPublish = await load("src/pending-publish.mjs");
const failureLog = await load("src/merge-failure-log.mjs");
const reviewSnapshot = await load("src/previous-review-snapshot.mjs");
const restartNotice = await load("src/review-restart-notice.mjs");
const sourceSync = await load("src/source-checkout-sync.mjs");
const checkoutSync = await load("src/checkout-sync.mjs");
const relanding = await load("src/base-relanding.mjs");
const submitProbe = await load("src/submit-probe.mjs");
const baseReconcile = await load("src/base-reconcile.mjs");
const baseRefresh = await load("src/review-base-refresh.mjs");
const config = await load("src/config.mjs");
const workspace = await load("src/workspace.mjs");
const { RevisorError } = await load("src/errors.mjs");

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

// The fixture: repo (the registered checkout, on main) with two feature branches.
const fixture = join(work, "fixture");
const repo = join(fixture, "repo");
mkdirSync(repo, { recursive: true });
sh(repo, "init", "-q", "-b", "main");
commit(repo, "initial", { "README.md": "# Example\n" });
sh(repo, "checkout", "-q", "-b", "feature/one");
commit(repo, "feat: one", { "src/one.js": "export const one = 1;\n" });
sh(repo, "checkout", "-q", "main");
sh(repo, "checkout", "-q", "-b", "feature/two");
commit(repo, "feat: two", { "src/two.js": "export const two = 2;\n" });
sh(repo, "checkout", "-q", "main");
mkdirSync(join(fixture, "state"), { recursive: true });
mkdirSync(join(fixture, "local"), { recursive: true });
// "GitHub": a bare repository the fake authenticated git fetches from, and a clone that pushes to it.
sh(fixture, "clone", "-q", "--bare", repo, join(fixture, "github.git"));
sh(fixture, "clone", "-q", join(fixture, "github.git"), join(fixture, "ghwork"));
// App credentials in a config of its own (a PEM-shaped placeholder, never a real key).
const configEnv = (root) => ({
  REVISOR_CONFIG_PATH: join(root, "home", "revisor-config.json"),
  REVISOR_MASTER_KEY: `parity-${"m".repeat(24)}`,
  HOME: join(root, "home"),
});
config.writeGitHubAppCredentials({
  appId: "12345",
  privateKey: ["-----BEGIN PRIVATE KEY-----", "A".repeat(64), "-----END PRIVATE KEY-----"].join("\n"),
}, configEnv(fixture));

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) cpSync(fixture, root, { recursive: true });

// ---- the two sides ----

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["merge"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native merge exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

function errorJson(error) {
  const out = { name: error?.name ?? "Error", message: error?.message ?? String(error) };
  if (Number.isInteger(error?.exitCode)) out.exitCode = error.exitCode;
  if (Array.isArray(error?.conflictedPaths)) out.conflictedPaths = error.conflictedPaths;
  return out;
}

// An error as the steps describe it: { name, message, stack } or { thrown: "text" }.
function errorOf(spec) {
  if (Object.hasOwn(spec, "thrown")) return spec.thrown;
  const error = new Error(spec.message);
  error.name = spec.name ?? "Error";
  error.stack = spec.stack;
  return error;
}

// The GitHub stand-ins of base-reconcile: a fixed token and git against the local "GitHub".
function fakeGitHub(fake, remoteCalls) {
  return {
    createClient: () => ({
      installationToken: async (repository) => {
        if (fake.tokenError) {
          const error = new RevisorError(fake.tokenError);
          if (fake.tokenErrorStatus) {
            error.status = fake.tokenErrorStatus;
            error.apiPath = `/repos/${repository}/installation`;
          }
          throw error;
        }
        return fake.token ?? "token-for-tests";
      },
    }),
    runRemoteGit: async ({ cwd, args: gitArgs, token, authorizedPublication = true }) => {
      remoteCalls.push({ args: gitArgs, token, authorizedPublication });
      const local = [...gitArgs];
      local[1] = fake.github;
      return workspace.git(cwd, local);
    },
  };
}

// recoverMergeIndexLock with a canned Structor: records each call and answers `response`.
async function recoverWithCannedStructor(repository, { platform, env, response, removeLock }) {
  const calls = [];
  const execute = async ({ command, args: callArgs, cwd, env: callEnv }) => {
    calls.push({ command, args: callArgs, cwd, env: Object.keys(callEnv) });
    if (removeLock) unlinkSync(join(cwd, ".git", "index.lock"));
    return response;
  };
  const recovered = await mergeRepository.recoverMergeIndexLock(repository, { env, platform, execute });
  return { recovered, calls };
}

const nodeCalls = {
  resolveMergeRepositoryPath: (options) => mergeRepository.resolveMergeRepositoryPath(options),
  catchUpMergeBaseFromSource: (options) => mergeRepository.catchUpMergeBaseFromSource(options),
  prepareMergeRepository: (options) => mergeRepository.prepareMergeRepository(options),
  readBaseDivergence: (options) => mergeRepository.readBaseDivergence(options),
  advanceMergeBaseAfterBootstrap: (options) => mergeRepository.advanceMergeBaseAfterBootstrap(options),
  recoverMergeIndexLock: (repository, options) => recoverWithCannedStructor(repository, options),
  isDeferredPublication: (value) => publicationState.isDeferredPublication(value),
  pendingPublishRef: (id) => pendingPublish.pendingPublishRef(id),
  rememberPendingPublish: (root, id, sha) => pendingPublish.rememberPendingPublish(root, id, sha),
  forgetPendingPublish: (root, id, sha) => pendingPublish.forgetPendingPublish(root, id, sha),
  deletePendingPublishRef: (root, ref, sha) => pendingPublish.deletePendingPublishRef(root, ref, sha),
  listPendingPublishes: (root) => pendingPublish.listPendingPublishes(root),
  mergeFailureMessage: (spec) => failureLog.mergeFailureMessage(errorOf(spec)),
  writeMergeFailureLog: ({ error, now, ...options }) => {
    let written = "";
    const record = failureLog.writeMergeFailureLog({
      ...options, error: errorOf(error), now: () => now, stream: { write: (text) => { written += text; } },
    });
    return { record, written };
  },
  previousReviewSnapshot: (pr) => reviewSnapshot.previousReviewSnapshot(pr),
  reviewRestartMessage: (pr, reason) => restartNotice.reviewRestartMessage(pr, reason),
  notifyReviewRestart: async (options) => {
    const sent = [];
    const result = await restartNotice.notifyReviewRestart({ ...options, notify: async (message) => { sent.push(message); return true; } });
    return { result, sent };
  },
  syncSourceCheckout: (options) => sourceSync.syncSourceCheckout(options),
  describeCheckoutSync: (state) => checkoutSync.describeCheckoutSync(state),
  sanitizeCheckoutSyncDetail: (text) => checkoutSync.sanitizeCheckoutSyncDetail(text),
  inspectCheckoutSync: (options) => checkoutSync.inspectCheckoutSync(options),
  conflictedPaths: (path) => relanding.conflictedPaths(path),
  conflictMessage: (baseRef, paths) => relanding.conflictMessage(baseRef, paths),
  relandHeadOnBase: (options) => relanding.relandHeadOnBase(options),
  probeBaseMergeability: (options) => submitProbe.probeBaseMergeability(options),
  reconcileBaseWithRemote: async ({ fake = {}, ...options }) => {
    const remoteCalls = [];
    const result = await baseReconcile.reconcileBaseWithRemote({ ...options, ...fakeGitHub(fake, remoteCalls) });
    return { result, remoteCalls };
  },
  refreshReviewBase: async ({ fake = {}, fastForwardOnly, ...options }) => {
    const remoteCalls = [];
    const logs = [];
    const { createClient, runRemoteGit } = fakeGitHub(fake, remoteCalls);
    const result = await baseRefresh.refreshReviewBase({
      ...options,
      reconcile: (input) => baseReconcile.reconcileBaseWithRemote({ ...input, createClient, runRemoteGit }),
      log: (event, detail, { level }) => logs.push([event, detail, level]),
    });
    return { result, logs, remoteCalls };
  },
};

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return { value: value === undefined ? null : JSON.parse(JSON.stringify(value)) };
  } catch (error) {
    return { error: errorJson(error) };
  }
}

// ---- steps ----

const ROOT = "$root";
const fill = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
// Private fetch refs carry a fresh UUID on each run.
const mask = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(root, "<root>")
  .replace(/(refs\/revisor\/[a-z-]+\/)[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}/g, "$1<uuid>"));

const NAME = "Example/Widget";
const statePath = `${ROOT}/state/revisor.json`;
const registered = { repository: NAME, rootPath: `${ROOT}/repo`, extra: "kept" };
const pr = (headRef, baseRef = "main") => ({ headRef, baseRef });
// The merge repository's directory, found by its prefix (the digest is part of what is compared).
const mergeRoot = (root) => {
  const parent = join(root, "state", "merge-repositories");
  const name = readdirSync(parent).find((entry) => entry.startsWith("example-widget-"));
  return name ? join(parent, name) : null;
};
const prepared = (root) => ({ ...registered, repository: NAME, registeredRootPath: `${root}/repo`, rootPath: mergeRoot(root) });

const steps = [
  ["resolveMergeRepositoryPath", [{ repository: registered, statePath }]],
  ["resolveMergeRepositoryPath", [{ repository: { repository: "Ünïcode  Repo!!" }, statePath }]],
  ["resolveMergeRepositoryPath", [{ repository: { repository: "---" }, statePath }]],
  ["resolveMergeRepositoryPath", [{ repository: { repository: "a/b.c_d-e" }, statePath: `${ROOT}/state/../state/x.json` }]],
  ["resolveMergeRepositoryPath", [{ repository: registered, statePath: "  " }]],
  ["resolveMergeRepositoryPath", [{ repository: registered, statePath: 5 }]],
  ["resolveMergeRepositoryPath", [{ repository: registered }]],
  ["prepareMergeRepository", [{ repository: { rootPath: `${ROOT}/repo` }, pullRequest: pr("feature/one"), statePath }]],
  ["prepareMergeRepository", [{ repository: registered, pullRequest: { headRef: "feature/one" }, statePath }]],
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("../one"), statePath }]],
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/one", "-main"), statePath }]],
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/missing"), statePath }]],
  // First preparation clones; the second only fetches.
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/one"), statePath }]],
  { git: (root) => [mergeRoot(root), "for-each-ref", "--format=%(refname) %(objectname)"] },
  { git: (root) => [mergeRoot(root), "config", "--get", "remote.revisor-source.url"] },
  { git: (root) => [mergeRoot(root), "status", "--porcelain=v1", "--branch"] },
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/two"), statePath }]],
  { git: (root) => [mergeRoot(root), "for-each-ref", "--format=%(refname) %(objectname)"] },
  { shell: (root) => { commit(`${root}/repo`, "main moves", { "CHANGELOG.md": "one\n" }); } },
  { call: (root) => ["readBaseDivergence", [{ repository: prepared(root), baseRef: "main" }]] },
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/one"), statePath }]],
  { git: (root) => [mergeRoot(root), "rev-parse", "main"] },
  { call: (root) => ["readBaseDivergence", [{ repository: prepared(root), baseRef: "main" }]] },
  // The merge repository ahead of the checkout: source_behind, and not diverged.
  { shell: (root) => {
    const merge = mergeRoot(root);
    sh(merge, "update-ref", "refs/heads/main", sh(merge, "commit-tree", "-p", "main", "-m", "merged", "main^{tree}"));
  } },
  { call: (root) => ["catchUpMergeBaseFromSource", [{ mergeRoot: mergeRoot(root), sourceRoot: `${root}/repo`, baseRef: "main", sourceDirectories: [`${root}/repo`] }]] },
  { call: (root) => ["readBaseDivergence", [{ repository: prepared(root), baseRef: "main" }]] },
  // Then the checkout moves elsewhere: diverged.
  { shell: (root) => { commit(`${root}/repo`, "main elsewhere", { "CHANGELOG.md": "two\n" }); } },
  { call: (root) => ["catchUpMergeBaseFromSource", [{ mergeRoot: mergeRoot(root), sourceRoot: `${root}/repo`, baseRef: "main", sourceDirectories: [`${root}/repo`] }]] },
  { call: (root) => ["readBaseDivergence", [{ repository: prepared(root), baseRef: "main" }]] },
  { git: (root) => [mergeRoot(root), "for-each-ref", "--format=%(refname) %(objectname)"] },
  { call: (root) => ["catchUpMergeBaseFromSource", [{ mergeRoot: mergeRoot(root), sourceRoot: `${root}/repo`, baseRef: "../x", sourceDirectories: [] }]] },
  ["readBaseDivergence", [{ repository: registered, baseRef: "main" }]],
  { call: (root) => ["readBaseDivergence", [{ repository: prepared(root), baseRef: "nope" }]] },
  // Bootstrap: realign the merge base with the checkout first, then advance by one commit.
  { shell: (root) => { const merge = mergeRoot(root); sh(merge, "update-ref", "refs/heads/main", sh(`${root}/repo`, "rev-parse", "main")); } },
  ["advanceMergeBaseAfterBootstrap", [{ repository: { repository: "Other/Repo", rootPath: `${ROOT}/repo` }, statePath, baseRef: "main", parentSha: "x", bootstrapSha: "y" }]],
  ["advanceMergeBaseAfterBootstrap", [{ repository: { repository: NAME }, statePath, baseRef: "main" }]],
  ["advanceMergeBaseAfterBootstrap", [{ repository: registered, statePath, baseRef: "a..b" }]],
  { call: (root) => {
    const parent = sh(`${root}/repo`, "rev-parse", "main");
    return ["advanceMergeBaseAfterBootstrap", [{ repository: registered, statePath, baseRef: "main", parentSha: parent, bootstrapSha: parent }]];
  } },
  { call: () => ["advanceMergeBaseAfterBootstrap", [{ repository: registered, statePath, baseRef: "main", parentSha: "0".repeat(40), bootstrapSha: "1".repeat(40) }]] },
  { shell: (root) => { commit(`${root}/repo`, "chore: bootstrap .revisor-version", { ".revisor-version": "1\n" }); } },
  { call: (root) => {
    const parent = sh(`${root}/repo`, "rev-parse", "main~1");
    return ["advanceMergeBaseAfterBootstrap", [{ repository: registered, statePath, baseRef: "main", parentSha: parent, bootstrapSha: "2".repeat(40) }]];
  } },
  { call: (root) => {
    const parent = sh(`${root}/repo`, "rev-parse", "main~1");
    const bootstrap = sh(`${root}/repo`, "rev-parse", "main");
    return ["advanceMergeBaseAfterBootstrap", [{ repository: registered, statePath, baseRef: "main", parentSha: parent, bootstrapSha: bootstrap }]];
  } },
  { git: (root) => [mergeRoot(root), "for-each-ref", "--format=%(refname) %(objectname)"] },
  // A clone whose identity was changed is refused.
  { shell: (root) => { sh(mergeRoot(root), "config", "revisor.repository", "Someone/Else"); } },
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/one"), statePath }]],
  { shell: (root) => { sh(mergeRoot(root), "config", "revisor.repository", NAME.toUpperCase()); } },
  ["prepareMergeRepository", [{ repository: registered, pullRequest: pr("feature/one"), statePath }]],
  // recoverMergeIndexLock with a canned Structor.
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "linux", env: {} }]] },
  { call: (root) => ["recoverMergeIndexLock", [{ ...prepared(root), registeredRootPath: undefined }, { platform: "win32", env: {} }]] },
  { call: (root) => ["recoverMergeIndexLock", [{ ...prepared(root), registeredRootPath: prepared(root).rootPath }, { platform: "win32", env: {} }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: {} }]] },
  { shell: (root) => { write(join(mergeRoot(root), ".git", "index.lock"), ""); } },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: {} }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: "relative/dir" } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32",
    env: { LOCALAPPDATA: `${root}/local`, PATH: "/bin", SECRET_TOKEN: "x", Temp: "/tmp" },
    response: { ok: true, stdout: "not json", stderr: "  structor broke \n" } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local` },
    response: { ok: false, stdout: "", stderr: "" } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local` },
    response: { ok: false, stdout: JSON.stringify({ ok: false, error: { code: "E_BUSY", message: "held" } }) } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local` },
    response: { ok: true, stdout: JSON.stringify({ ok: false, error: { code: "E_X" } }) } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local` },
    response: { ok: true, stdout: JSON.stringify({ ok: true, operation: "lock clear", result: { removed: [] } }) } }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local`, windir: "C:/w" },
    response: { ok: true, stdout: JSON.stringify({ ok: true, operation: "lock clear", result: { removed: ["index.lock"] } }) }, removeLock: true }]] },
  { call: (root) => ["recoverMergeIndexLock", [prepared(root), { platform: "win32", env: { LOCALAPPDATA: `${root}/local` } }]] },

  // ---- publication records ----
  ["isDeferredPublication", [{ publication: "deferred" }]],
  ["isDeferredPublication", [{ publication: "published" }]],
  ["isDeferredPublication", [null]],
  ["isDeferredPublication", ["deferred"]],
  ["pendingPublishRef", ["lpr_1"]],
  ["pendingPublishRef", [42]],
  { call: (root) => ["rememberPendingPublish", [mergeRoot(root), "lpr_1", sh(mergeRoot(root), "rev-parse", "main")]] },
  { call: (root) => ["rememberPendingPublish", [mergeRoot(root), 7, sh(mergeRoot(root), "rev-parse", "feature/one")]] },
  { call: (root) => ["listPendingPublishes", [mergeRoot(root)]] },
  { call: (root) => ["forgetPendingPublish", [mergeRoot(root), "lpr_1", sh(mergeRoot(root), "rev-parse", "feature/one")]] },
  { call: (root) => ["forgetPendingPublish", [mergeRoot(root), "lpr_1", sh(mergeRoot(root), "rev-parse", "main")]] },
  { call: (root) => ["deletePendingPublishRef", [mergeRoot(root), pendingPublish.pendingPublishRef(7), sh(mergeRoot(root), "rev-parse", "feature/one")]] },
  { call: (root) => ["listPendingPublishes", [mergeRoot(root)]] },
  ["mergeFailureMessage", [{ name: "RevisorError", message: "push rejected" }]],
  ["mergeFailureMessage", [{ thrown: "a plain string" }]],
  ["mergeFailureMessage", [{ name: "Error", message: `token=${"ghp_"}${"a".repeat(36)} leaked\nsecond line` }]],
  ["mergeFailureMessage", [{ name: "Error", message: "x".repeat(2100) + "é".repeat(10) }]],
  ["writeMergeFailureLog", [{ error: { name: "MergeConflictError", message: "conflict", stack: "MergeConflictError: conflict\n    at merge (local-merge.mjs:1:1)" },
    repository: { repository: NAME }, pullRequest: { id: "lpr_9", number: 9, headRef: "feature/one", baseRef: "main" },
    mergeRootPath: `${ROOT}/state/m`, now: "2026-12-01T00:00:00.000Z" }]],
  ["writeMergeFailureLog", [{ error: { thrown: "boom" }, repository: {}, pullRequest: { id: "lpr_10" }, now: "2026-12-02T00:00:00.000Z" }]],
  ["writeMergeFailureLog", [{ error: { name: "Error", message: "m", stack: "s".repeat(17000) }, repository: { repository: NAME }, pullRequest: {}, now: "t" }]],
  ["previousReviewSnapshot", [{ id: "lpr_1", jobId: "j", headSha: "h", reviewReport: "big", anatomia: { a: 1 }, ci: null, unknown: 1 }]],
  ["previousReviewSnapshot", [null]],
  ["previousReviewSnapshot", ["text"]],
  ["previousReviewSnapshot", [[1, 2]]],
  ["reviewRestartMessage", [{ repository: NAME, number: 3, reviewLane: "fast" }, "manual"]],
  ["reviewRestartMessage", [{ repository: NAME, number: 4 }, "risk_reassessment"]],
  ["reviewRestartMessage", [{ repository: NAME }, "something_new"]],
  ["notifyReviewRestart", [{ pullRequest: { repository: NAME, number: 3, sessionId: "s1" }, reason: "interrupted", baseUrl: "http://127.0.0.1:1" }]],
  ["notifyReviewRestart", [{ pullRequest: { repository: NAME, number: 3, noticeSessionId: "n1", sessionId: "s1" }, reason: "stale_content", baseUrl: "http://x" }]],
  ["notifyReviewRestart", [{ pullRequest: { repository: NAME, number: 3 }, reason: "manual", baseUrl: "http://x" }]],
  ["notifyReviewRestart", [{ pullRequest: { repository: NAME, number: 3, sessionId: "s1" }, reason: "manual", baseUrl: "" }]],

  // ---- the registered checkout after a merge ----
  ["describeCheckoutSync", ["worktree_dirty"]],
  ["describeCheckoutSync", ["other"]],
  ["sanitizeCheckoutSyncDetail", ["fatal: unable to access 'http://192.168.1.20:8080/repo.git/': refused"]],
  ["sanitizeCheckoutSyncDetail", ["error at /home/someone/work/repo/.git/index.lock and C:\\Users\\someone\\repo\\file.txt"]],
  ["sanitizeCheckoutSyncDetail", ["  many   spaces\n\tand tabs  "]],
  ["sanitizeCheckoutSyncDetail", [`see https://printer.local/status and http://localhost:3000/x ${"y".repeat(2100)}`]],
  ["syncSourceCheckout", [{ sourceRootPath: `${ROOT}/repo`, mergeRootPath: "", baseRef: "main" }]],
  ["syncSourceCheckout", [{ sourceRootPath: "repo", mergeRootPath: `${ROOT}/state`, baseRef: "main" }]],
  ["syncSourceCheckout", [{ sourceRootPath: `${ROOT}/repo`, mergeRootPath: `${ROOT}/REPO/`, baseRef: "main" }]],
  { call: (root) => ["syncSourceCheckout", [{ sourceRootPath: `${root}/repo`, mergeRootPath: mergeRoot(root), baseRef: "a..b" }]] },
  { call: (root) => ["syncSourceCheckout", [{ sourceRootPath: `${root}/repo`, mergeRootPath: mergeRoot(root), baseRef: "main" }]] },
  { shell: (root) => {
    const merge = mergeRoot(root);
    sh(merge, "update-ref", "refs/heads/main", sh(merge, "commit-tree", "-p", "main", "-m", "squash merge", "feature/one^{tree}"));
  } },
  { call: (root) => ["inspectCheckoutSync", [{ repoPath: `${root}/repo`, baseRef: "main", mergeCommitSha: sh(mergeRoot(root), "rev-parse", "main") }]] },
  { call: (root) => ["syncSourceCheckout", [{ sourceRootPath: `${root}/repo`, mergeRootPath: mergeRoot(root), baseRef: "main" }]] },
  { git: (root) => [`${root}/repo`, "log", "--format=%H %s", "-3", "main"] },
  { git: (root) => [`${root}/repo`, "status", "--porcelain=v1"] },
  { call: (root) => ["inspectCheckoutSync", [{ repoPath: `${root}/repo`, baseRef: "main", mergeCommitSha: sh(mergeRoot(root), "rev-parse", "main") }]] },
  { call: (root) => ["inspectCheckoutSync", [{ repoPath: `${root}/repo`, baseRef: "main", mergeCommitSha: sh(`${root}/repo`, "rev-parse", "feature/one") }]] },
  { shell: (root) => { write(join(root, "repo", "README.md"), "# changed\n"); } },
  { call: (root) => ["inspectCheckoutSync", [{ repoPath: `${root}/repo`, baseRef: "main", mergeCommitSha: sh(`${root}/repo`, "rev-parse", "feature/one") }]] },
  { shell: (root) => { sh(`${root}/repo`, "checkout", "--", "README.md"); } },
  ["inspectCheckoutSync", [{ repoPath: `${ROOT}/repo`, baseRef: "main", mergeCommitSha: "f".repeat(40) }]],
  ["inspectCheckoutSync", [{ repoPath: `${ROOT}/repo`, baseRef: "nope", mergeCommitSha: "f".repeat(40) }]],
  ["inspectCheckoutSync", [{ repoPath: `${ROOT}/repo`, baseRef: "main", mergeCommitSha: "HEAD" }]],
  { shell: (root) => { commit(`${root}/repo`, "local only", { "LOCAL.md": "local\n" }); } },
  { call: (root) => ["syncSourceCheckout", [{ sourceRootPath: `${root}/repo`, mergeRootPath: mergeRoot(root), baseRef: "main" }]] },
  { git: (root) => [`${root}/repo`, "for-each-ref", "refs/revisor"] },

  // ---- landing a head on the current base ----
  { shell: (root) => {
    const r = `${root}/repo`;
    sh(r, "checkout", "-q", "-b", "feature/conflict", "main~4");
    commit(r, "feat: conflict", { "CHANGELOG.md": "three\n" });
    sh(r, "checkout", "-q", "main");
  } },
  ["conflictMessage", ["main", []]],
  ["conflictMessage", ["main", ["a.txt", "dir/b \"quoted\".txt", "é.md"]]],
  ["conflictMessage", ["main", Array.from({ length: 25 }, (_, i) => `file-${i}.txt`)]],
  ["conflictMessage", ["main", ["p/".repeat(150)]]],
  { call: (root) => ["relandHeadOnBase", [{ repoPath: `${root}/repo`, worktreePath: `${root}/wt/clean`, baseSha: sh(`${root}/repo`, "rev-parse", "main"), headSha: sh(`${root}/repo`, "rev-parse", "feature/two"), baseRef: "main" }]] },
  { git: (root) => [`${root}/wt/clean`, "status", "--porcelain=v1"] },
  { call: (root) => ["relandHeadOnBase", [{ repoPath: `${root}/repo`, worktreePath: `${root}/wt/conflict`, baseSha: sh(`${root}/repo`, "rev-parse", "main"), headSha: sh(`${root}/repo`, "rev-parse", "feature/conflict"), baseRef: "main" }]] },
  { call: (root) => ["conflictedPaths", [`${root}/wt/conflict`]] },
  // review_checkout sparse: the squash lands on a worktree with only the changed files and the root written.
  { call: (root) => ["relandHeadOnBase", [{ repoPath: `${root}/repo`, worktreePath: `${root}/wt/sparse`, baseSha: sh(`${root}/repo`, "rev-parse", "main"), headSha: sh(`${root}/repo`, "rev-parse", "feature/two"), baseRef: "main", checkout: "sparse" }]] },
  { git: (root) => [`${root}/wt/sparse`, "status", "--porcelain=v1"] },
  { git: (root) => [`${root}/wt/sparse`, "ls-files", "-t"] },
  { git: (root) => [`${root}/wt/sparse`, "write-tree"] },
  { git: (root) => [`${root}/wt/clean`, "write-tree"] },
  { call: (root) => ["relandHeadOnBase", [{ repoPath: `${root}/repo`, worktreePath: `${root}/wt/sparse-conflict`, baseSha: sh(`${root}/repo`, "rev-parse", "main"), headSha: sh(`${root}/repo`, "rev-parse", "feature/conflict"), baseRef: "main", checkout: "sparse" }]] },
  ["conflictedPaths", [`${ROOT}/no-such-dir`]],
  ["relandHeadOnBase", [{ repoPath: `${ROOT}/repo`, worktreePath: `${ROOT}/wt/x`, baseSha: "main", headSha: "f".repeat(40), baseRef: "main" }]],
  { shell: (root) => {
    sh(`${root}/repo`, "worktree", "remove", "--force", `${root}/wt/clean`);
    sh(`${root}/repo`, "worktree", "remove", "--force", `${root}/wt/conflict`);
    sh(`${root}/repo`, "worktree", "remove", "--force", `${root}/wt/sparse`);
  } },
  { call: (root) => ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${root}/repo` }, baseRef: "main", headSha: sh(`${root}/repo`, "rev-parse", "feature/two") }]] },
  { call: (root) => ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${root}/repo` }, baseRef: "main", headSha: sh(`${root}/repo`, "rev-parse", "feature/conflict") }]] },
  { call: (root) => ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${root}/repo`, reviewCheckout: "sparse" }, baseRef: "main", headSha: sh(`${root}/repo`, "rev-parse", "feature/two") }]] },
  { call: (root) => ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${root}/repo`, reviewCheckout: "sparse" }, baseRef: "main", headSha: sh(`${root}/repo`, "rev-parse", "feature/conflict") }]] },
  { call: (root) => ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${root}/repo` }, baseRef: "gone", headSha: sh(`${root}/repo`, "rev-parse", "feature/two") }]] },
  ["probeBaseMergeability", [{ mergeRepository: { rootPath: `${ROOT}/repo` }, baseRef: "main", headSha: "main" }]],
  { git: (root) => [`${root}/repo`, "worktree", "list", "--porcelain"] },
  { shell: (root) => { write(join(root, "probe-dirs.txt"), readdirSync(`${root}/repo`).filter((name) => name.startsWith(".probe-")).join("\n")); } },
  { git: (root) => [root, "--no-pager", "diff", "--no-index", "--", "/dev/null", "probe-dirs.txt"] },

  // ---- the base against GitHub ----
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: { ...configEnv(root), REVISOR_CONFIG_PATH: `${root}/missing/config.json` }, fake: { github: `${root}/github.git` } }]] },
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git`, tokenError: "GitHub API GET /repos/x/installation returned 500" } }]] },
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { shell: (root) => {
    const work = `${root}/ghwork`;
    sh(work, "fetch", "-q", mergeRoot(root), "main");
    sh(work, "reset", "-q", "--hard", "FETCH_HEAD");
    commit(work, "on GitHub", { "GITHUB.md": "remote\n" });
    sh(work, "push", "-q", `${root}/github.git`, "HEAD:main");
  } },
  { call: (root) => ["refreshReviewBase", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { git: (root) => [mergeRoot(root), "log", "--format=%H %P %s", "-2", "main"] },
  { shell: (root) => {
    const merge = mergeRoot(root);
    sh(merge, "update-ref", "refs/heads/main", sh(merge, "commit-tree", "-p", "main", "-m", "local only", "feature/two^{tree}"));
    const work = `${root}/ghwork`;
    commit(work, "remote only", { "REMOTE.md": "remote\n" });
    sh(work, "push", "-q", `${root}/github.git`, "HEAD:main");
  } },
  { call: (root) => ["refreshReviewBase", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    fastForwardOnly: true, env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { git: (root) => [mergeRoot(root), "log", "--format=%H %P %s", "-3", "main"] },
  { git: (root) => [mergeRoot(root), "for-each-ref", "refs/revisor"] },
  { shell: (root) => {
    const merge = mergeRoot(root);
    sh(merge, "fetch", "-q", `${root}/repo`, "feature/conflict");
    sh(merge, "update-ref", "refs/heads/main", sh(merge, "commit-tree", "-p", "main", "-m", "local clash", "FETCH_HEAD^{tree}"));
    const work = `${root}/ghwork`;
    sh(work, "fetch", "-q", mergeRoot(root), "main");
    sh(work, "reset", "-q", "--hard", "FETCH_HEAD~1");
    commit(work, "remote clash", { "CHANGELOG.md": "remote clash\n" });
    sh(work, "push", "-q", "-f", `${root}/github.git`, "HEAD:main");
  } },
  { call: (root) => ["reconcileBaseWithRemote", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git` } }]] },
  { call: (root) => ["refreshReviewBase", [{ repository: { repository: NAME, rootPath: mergeRoot(root) }, baseRef: "main",
    env: configEnv(root), fake: { github: `${root}/github.git`, tokenError: "GitHub API GET /repos/x/installation returned 404", tokenErrorStatus: 404 } }]] },
  { git: (root) => [mergeRoot(root), "worktree", "list", "--porcelain"] },
];

const native = new NativeSide();
let passed = 0;
const failures = [];

for (const [index, step] of steps.entries()) {
  if (!Array.isArray(step) && step.shell) {
    for (const root of Object.values(sides)) step.shell(root);
    continue;
  }
  const outcomes = {};
  let label = "step";
  for (const [side, root] of Object.entries(sides)) {
    let outcome;
    if (!Array.isArray(step) && step.git) {
      const [cwd, ...gitArgs] = step.git(root);
      label = `git ${gitArgs[0]}`;
      const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
      outcome = { status: result.status, stdout: result.stdout };
    } else {
      const [name, callArgs] = Array.isArray(step) ? step : step.call(root);
      label = name;
      const filled = fill(callArgs, root);
      outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
    }
    outcomes[side] = mask(outcome, root);
  }
  const same = JSON.stringify(outcomes.node) === JSON.stringify(outcomes.native);
  if (same) passed += 1;
  else failures.push({ index, label, node: outcomes.node, native: outcomes.native });
  if (show) console.log(`${same ? "ok  " : "DIFF"} #${index} ${label} ${JSON.stringify(outcomes.node).slice(0, 200)}`);
}
native.close();

const total = passed + failures.length;
for (const failure of failures) {
  console.error(`DIFF #${failure.index} ${failure.label}\n  node:   ${JSON.stringify(failure.node)}\n  native: ${JSON.stringify(failure.native)}`);
}
console.log(`merge parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
