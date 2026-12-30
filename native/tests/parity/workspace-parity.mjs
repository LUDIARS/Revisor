#!/usr/bin/env node
// Stage 5a parity for the review worker's process boundary and Git workspace: builds one fixture
// (a registered checkout and a merge repository with fixed commit dates, so both sides get the same
// SHAs), copies it twice, then makes the same calls on src/process.mjs, src/workspace.mjs,
// src/review-diff.mjs, src/scratch-space.mjs, src/git-trust.mjs and commitAndAdvanceAutofix of
// src/runner.mjs (one copy) and on `revisor-native workspace` (the other), and compares values and
// errors. Each side's root path compares as <root>, a mkdtemp suffix as <tmp>, and the trust
// config's digest as <digest>.
//
//   node native/tests/parity/workspace-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { chmodSync, cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "./lines.mjs";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-workspace-parity-"));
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

const processModule = await load("src/process.mjs");
const workspace = await load("src/workspace.mjs");
const reviewDiff = await load("src/review-diff.mjs");
const scratch = await load("src/scratch-space.mjs");
const trust = await load("src/git-trust.mjs");
const gitRuntime = await load("src/git-runtime.mjs");
const { commitAndAdvanceAutofix } = await load("src/runner.mjs");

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

// The fixture: repo (registered checkout, on main) and merge (the merge repository, main ahead).
const fixture = join(work, "fixture");
const repo = join(fixture, "repo");
mkdirSync(repo, { recursive: true });
sh(repo, "init", "-q", "-b", "main");
commit(repo, "initial", { "README.md": "# Example\n", "src/app.js": "export const a = 1;\n" });
commit(repo, "second", { "src/app.js": "export const a = 2;\n" });
const branchFrom = (name, from = "main") => sh(repo, "branch", name, from);
branchFrom("feature/one");
sh(repo, "checkout", "-q", "feature/one");
commit(repo, "feat: one", { "src/one.js": "export const one = 1;\n", "docs/one.md": "one\n" });
sh(repo, "checkout", "-q", "main");
branchFrom("feature/two");
sh(repo, "checkout", "-q", "feature/two");
commit(repo, "feat: two", { "src/two.js": "export const two = 2;\n" });
sh(repo, "checkout", "-q", "-b", "feature/two-next");
commit(repo, "feat: two next", { "src/two.js": "export const two = 22;\n" });
sh(repo, "checkout", "-q", "main");
branchFrom("feature/three");
sh(repo, "checkout", "-q", "feature/three");
commit(repo, "feat: three", { "src/three.js": "export const three = 3;\n" });
commit(repo, "outside commit", { "src/three.js": "export const three = 33;\n" });
sh(repo, "checkout", "-q", "main");
branchFrom("feature/four");
sh(repo, "checkout", "-q", "feature/four");
commit(repo, "feat: four", { "src/four.js": "export const four = 4;\n" });
write(join(repo, "src/four.js"), "export const four = 44;\n");
sh(repo, "add", "--all");
sh(repo, "commit", "-q", "-m", "fix(pr-review): apply automated review fixes", "-m", "Revisor-Autofix: true");
sh(repo, "checkout", "-q", "-b", "feature/four-next");
commit(repo, "feat: four next", { "src/four.js": "export const four = 444;\n" });
sh(repo, "checkout", "-q", "main");
branchFrom("feature/four-other", "feature/four~1");
sh(repo, "checkout", "-q", "feature/four-other");
commit(repo, "feat: four other", { "src/four.js": "export const four = 0;\n" });
sh(repo, "checkout", "-q", "main");
branchFrom("feature/gitlink");
sh(repo, "checkout", "-q", "feature/gitlink");
sh(repo, "update-index", "--add", "--cacheinfo", `160000,${"1".repeat(40)},vendor/lib`);
sh(repo, "commit", "-q", "-m", "chore: bump vendor/lib");
sh(repo, "checkout", "-q", "main");
branchFrom("feature/same");
const merge = join(fixture, "merge");
sh(fixture, "clone", "-q", "--no-local", repo, merge);
commit(merge, "main moved on", { "CHANGELOG.md": "moved\n" });
mkdirSync(join(fixture, "bin"), { recursive: true });
const tool = (name, body) => {
  write(join(fixture, "bin", name), `#!/bin/sh\n${body}\n`);
  chmodSync(join(fixture, "bin", name), 0o755);
};
tool("echo-tool", 'printf "args:%s\\n" "$*"; if [ -t 0 ]; then :; else printf "stdin:"; cat; printf "\\n"; fi; printf "err-line\\n" >&2; exit "${1:-0}"');
tool("sleeper", "sleep 5");
tool("claude", 'printf "claude:%s\\n" "$*"; printf "key:%s\\n" "${ANTHROPIC_API_KEY:-unset}"; printf "stdin:"; cat');
tool("codex", 'printf "codex:%s\\n" "$*"; cat');
write(join(fixture, "home", ".gitconfig"), "[user]\n\tname = Example Author\n");

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) cpSync(fixture, root, { recursive: true });

// ---- the two sides ----

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["workspace"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native workspace exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

function errorJson(error) {
  const out = { name: error?.name ?? "Error", message: error?.message ?? String(error) };
  if (Number.isInteger(error?.exitCode)) out.exitCode = error.exitCode;
  return out;
}

const nodeCalls = {
  runProcess: (options) => processModule.runProcess(options),
  runNamedCli: (options) => processModule.runNamedCli(options),
  isGitCommand: (command) => gitRuntime.isGitCommand(command),
  resolveTrustConfigPath: (env) => trust.resolveTrustConfigPath({ env }),
  buildTrustConfig: (user, dirs) => trust.buildTrustConfig(user, dirs),
  gitTrustEnv: (env, dirs) => trust.gitTrustEnv({ env, safeDirectories: dirs }),
  git: (cwd, gitArgs) => workspace.git(cwd, gitArgs),
  gitWithoutLfs: (cwd, gitArgs) => workspace.gitWithoutLfs(cwd, gitArgs),
  assertSafeRef: (value, label) => { workspace.assertSafeRef(value, label); return null; },
  assertSafeSha: (value, label) => { workspace.assertSafeSha(value, label); return null; },
  resolveScratchRoot: (settings) => scratch.resolveScratchRoot(settings),
  makeScratchDir: (prefix, settings) => scratch.makeScratchDir(prefix, settings),
  trackedChanges: (path) => workspace.trackedChanges(path),
  branchWorktree: (path, ref) => workspace.branchWorktree(path, ref),
  isAncestor: (path, a, b) => workspace.isAncestor(path, a, b),
  resolveReviewDiffOrigin: (options) => workspace.resolveReviewDiffOrigin(options),
  inspectLocalPullRequest: (path, head, base) => workspace.inspectLocalPullRequest(path, head, base),
  prepareLocalWorktrees: (request, settings) => workspace.prepareLocalWorktrees(request, settings ?? {}),
  cleanupWorktrees: async (path, worktrees) => { await workspace.cleanupWorktrees(path, worktrees); return null; },
  diffPatchId: (path, sha, base) => workspace.diffPatchId(path, sha, base),
  revisorAutofixOnly: (path, a, b) => workspace.revisorAutofixOnly(path, a, b),
  advanceLocalBranch: (path, ref, expected, next) => workspace.advanceLocalBranch(path, ref, expected, next),
  commitAndAdvanceAutofix: (cwd, path, request) => commitAndAdvanceAutofix(cwd, path, request),
  readChangeProfile: (cwd, mergeBase) => reviewDiff.readChangeProfile(cwd, mergeBase),
  parseGitlinkPaths: (raw) => reviewDiff.parseGitlinkPaths(raw),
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
const mask = (value, root) => JSON.parse(JSON.stringify(value)
  .replaceAll(root, "<root>")
  .replace(/(revisor-local-pr-|scratch-)[A-Za-z0-9]{6}/g, "$1<tmp>")
  .replace(/git-trust\.gitconfig\.[0-9a-f]{16}/g, "git-trust.gitconfig.<digest>"));

const pathEnv = `${ROOT}/bin:${process.env.PATH}`;
const toolEnv = { PATH: pathEnv, HOME: `${ROOT}/home`, LANG: "C" };
const sha = (ref) => sh(repo, "rev-parse", ref);
const main = sha("main");
const one = sha("feature/one");
const two = sha("feature/two");
const twoNext = sha("feature/two-next");
const three = sha("feature/three");
const four = sha("feature/four");
const fourParent = sha("feature/four~1");
const fourNext = sha("feature/four-next");
const fourOther = sha("feature/four-other");
const gitlink = sha("feature/gitlink");
const request = (headRef, headSha) => ({
  rootPath: `${ROOT}/repo`, reviewRootPath: `${ROOT}/merge`, headRef, baseRef: "main", headSha,
});
const fakeKey = `sk-${"x".repeat(8)}`;

const steps = [
  ["assertSafeRef", ["feature/one", "head_ref"]],
  ["assertSafeRef", ["-x", "head_ref"]],
  ["assertSafeRef", ["a..b", "base_ref"]],
  ["assertSafeRef", ["a/", "branch"]],
  ["assertSafeSha", [one, "sha"]],
  ["assertSafeSha", ["zz", "sha"]],
  ["assertSafeSha", [5, "base sha"]],
  ["isGitCommand", ["git"]],
  ["isGitCommand", ["/usr/bin/git"]],
  ["isGitCommand", ["C:\\Git\\cmd\\git.exe"]],
  ["isGitCommand", ["gitx"]],
  ["parseGitlinkPaths", [`:160000 160000 ${"1".repeat(40)} ${"2".repeat(40)} M\0vendor/lib\0:100644 100644 ${"3".repeat(40)} ${"4".repeat(40)} M\0src/a.js\0`]],
  ["parseGitlinkPaths", [""]],
  ["resolveScratchRoot", [{}]],
  ["resolveScratchRoot", [{ reviewScratchRoot: "relative/dir" }]],
  ["resolveScratchRoot", [{ reviewScratchRoot: `  ${ROOT}/scratch  ` }]],
  ["makeScratchDir", ["scratch-", { reviewScratchRoot: `${ROOT}/scratch-parent/nested` }]],
  ["buildTrustConfig", [null, [`${ROOT}/b`, `${ROOT}/a`, `${ROOT}/a`]]],
  ["buildTrustConfig", [`${ROOT}/home/.gitconfig`, [`${ROOT}/repo`]]],
  ["buildTrustConfig", [null, [`${ROOT}/bad\u0001path`]]],
  ["resolveTrustConfigPath", [{ HOME: "/home/example" }]],
  ["resolveTrustConfigPath", [{ HOME: "/home/example", REVISOR_GIT_TRUST_CONFIG: "/etc/trust" }]],
  ["resolveTrustConfigPath", [{}]],
  ["gitTrustEnv", [{ HOME: `${ROOT}/home` }, []]],
  ["gitTrustEnv", [{ HOME: `${ROOT}/home` }, [`${ROOT}/merge`, `${ROOT}/repo`]], { trustFile: true }],
  ["gitTrustEnv", [{ HOME: `${ROOT}/home`, GIT_CONFIG_GLOBAL: `${ROOT}/home/.gitconfig` }, [`${ROOT}/repo`]], { trustFile: true }],
  ["runProcess", [{ command: "echo-tool", args: ["0", "a b"], cwd: `${ROOT}/repo`, stdin: "hello", env: toolEnv }]],
  ["runProcess", [{ command: "echo-tool", args: ["3"], cwd: `${ROOT}/repo`, env: toolEnv }]],
  ["runProcess", [{ command: "no-such-cmd-xyz", args: [], cwd: `${ROOT}/repo`, env: toolEnv }]],
  ["runProcess", [{ command: "sleeper", args: [], cwd: `${ROOT}/repo`, env: toolEnv, timeoutMs: 300 }]],
  ["runProcess", [{ command: "git", args: ["rev-parse", "--abbrev-ref", "HEAD"], cwd: `${ROOT}/repo`, env: toolEnv }]],
  ["runNamedCli", [{ name: "echo-tool", args: ["0", "x"], cwd: `${ROOT}/repo`, stdin: "in", env: toolEnv }]],
  ["runNamedCli", [{ name: "claude", args: ["--model", "opus", "--print"], cwd: `${ROOT}/repo`, stdin: "prompt",
    env: { ...toolEnv, ANTHROPIC_API_KEY: fakeKey } }]],
  ["runNamedCli", [{ name: "codex", args: ["exec", "--model", "sol", "-"], cwd: `${ROOT}/repo`, stdin: "prompt", env: toolEnv }]],
  ["git", [`${ROOT}/repo`, ["rev-parse", "--verify", "refs/heads/nope"]]],
  ["gitWithoutLfs", [`${ROOT}/repo`, ["rev-parse", "HEAD"]]],
  ["isAncestor", [`${ROOT}/repo`, main, one]],
  ["isAncestor", [`${ROOT}/repo`, one, two]],
  ["isAncestor", [`${ROOT}/repo`, "0".repeat(40), one]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "feature/one", "main"]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "main", "main"]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "feature/same", "main"]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "feature/missing", "main"]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "--evil", "main"]],
  ["resolveReviewDiffOrigin", [{ sourceRepoPath: `${ROOT}/repo`, baseRepoPath: `${ROOT}/merge`, headRef: "feature/one", baseRef: "main" }]],
  { shell: [["repo", "worktree", "add", "-q", `${ROOT}/wt-two`, "feature/two"]] },
  ["branchWorktree", [`${ROOT}/repo`, "feature/two"]],
  ["branchWorktree", [`${ROOT}/repo`, "feature/one"]],
  ["trackedChanges", [`${ROOT}/wt-two`]],
  { write: [["wt-two/src/two.js", "export const two = 0;\n"], ["wt-two/untracked.txt", "x\n"]] },
  ["trackedChanges", [`${ROOT}/wt-two`]],
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "feature/two", "main"]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/two", two, twoNext]],
  { shell: [["wt-two", "checkout", "-q", "--", "src/two.js"]] },
  ["inspectLocalPullRequest", [`${ROOT}/repo`, "feature/two", "main"]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/two", two, twoNext]],
  ["git", [`${ROOT}/wt-two`, ["rev-parse", "HEAD"]]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/three", sha("feature/three~1"), three]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/three", "feature/three~1", three]],
  ["revisorAutofixOnly", [`${ROOT}/repo`, fourParent, four]],
  ["revisorAutofixOnly", [`${ROOT}/repo`, sha("feature/three~1"), three]],
  ["revisorAutofixOnly", [`${ROOT}/repo`, four, four]],
  ["revisorAutofixOnly", [`${ROOT}/repo`, "0".repeat(40), four]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/four", fourParent, four]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/four", fourParent, fourOther]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "feature/four", fourParent, fourNext]],
  ["git", [`${ROOT}/repo`, ["rev-parse", "refs/heads/feature/four"]]],
  ["advanceLocalBranch", [`${ROOT}/repo`, "-bad", fourParent, fourNext]],
  ["diffPatchId", [`${ROOT}/repo`, one, main]],
  ["diffPatchId", [`${ROOT}/repo`, main, main]],
  ["diffPatchId", [`${ROOT}/repo`, "--x", main]],
  ["prepareLocalWorktrees", [{ ...request("feature/one", one), rootPath: "" }, {}]],
  ["prepareLocalWorktrees", [{ ...request("feature/one", one), reviewRootPath: undefined }, {}]],
  ["prepareLocalWorktrees", [request("feature/one", main), { reviewScratchRoot: `${ROOT}/scratch` }]],
  // review_checkout sparse: only the changed files and the root are written; the rest is skip-worktree.
  ["prepareLocalWorktrees", [{ ...request("feature/one", one), reviewCheckout: "sparse" }, { reviewScratchRoot: `${ROOT}/scratch` }], { keep: "sp" }],
  { use: "sp", call: (wt) => ["git", [wt.head, ["ls-files", "-t"]]] },
  { use: "sp", call: (wt) => ["git", [wt.base, ["ls-files", "-t"]]] },
  { use: "sp", call: (wt) => ["git", [wt.head, ["status", "--porcelain"]]] },
  { use: "sp", exists: (wt) => [`${wt.head}/README.md`, `${wt.head}/src/one.js`, `${wt.head}/docs/one.md`, `${wt.head}/src/app.js`, `${wt.base}/src/app.js`] },
  { use: "sp", call: (wt) => ["readChangeProfile", [wt.head, wt.mergeBase]] },
  { use: "sp", call: (wt) => ["cleanupWorktrees", [`${ROOT}/repo`, wt]] },
  ["prepareLocalWorktrees", [request("feature/one", one.toUpperCase()), { reviewScratchRoot: `${ROOT}/scratch` }], { keep: "pr" }],
  { use: "pr", call: (wt) => ["readChangeProfile", [wt.head, wt.mergeBase]] },
  { use: "pr", call: (wt) => ["git", [wt.base, ["rev-parse", "HEAD"]]] },
  { use: "pr", write: (wt) => [[`${wt.head}/src/new file.js`, "export const n = 1;\n"], [`${wt.head}/docs/naïve.md`, "doc\n"]] },
  { use: "pr", call: (wt) => ["readChangeProfile", [wt.head, wt.mergeBase]] },
  { use: "pr", call: (wt) => ["commitAndAdvanceAutofix", [wt.head, `${ROOT}/repo`, request("feature/one", one)]] },
  ["git", [`${ROOT}/repo`, ["log", "-1", "--format=%s%n%b%n%an <%ae>", "refs/heads/feature/one"]]],
  { use: "pr", call: (wt) => ["commitAndAdvanceAutofix", [wt.head, `${ROOT}/repo`, request("feature/one", one)]] },
  { use: "pr", call: (wt) => ["cleanupWorktrees", [`${ROOT}/repo`, wt]] },
  { use: "pr", exists: (wt) => [wt.root, wt.head] },
  ["git", [`${ROOT}/repo`, ["worktree", "list", "--porcelain"]]],
  ["prepareLocalWorktrees", [request("feature/gitlink", gitlink), { reviewScratchRoot: `${ROOT}/scratch` }], { keep: "gl" }],
  { use: "gl", call: (wt) => ["readChangeProfile", [wt.head, wt.mergeBase]] },
  { use: "gl", call: (wt) => ["cleanupWorktrees", [`${ROOT}/repo`, wt]] },
  ["prepareLocalWorktrees", [request("feature/two", twoNext), { reviewScratchRoot: `${ROOT}/scratch` }], { keep: "two" }],
  { use: "two", call: (wt) => ["commitAndAdvanceAutofix", [wt.head, `${ROOT}/repo`, request("feature/two", twoNext)]] },
  { use: "two", call: (wt) => ["cleanupWorktrees", [`${ROOT}/repo`, wt]] },
];

const native = new NativeSide();
let passed = 0;
const failures = [];
const kept = { node: {}, native: {} };
const read = (path) => (existsSync(path) ? readFileSync(path, "utf8") : null);

for (const [index, step] of steps.entries()) {
  if (!Array.isArray(step) && step.shell) {
    for (const root of Object.values(sides)) for (const [dir, ...rest] of step.shell) sh(join(root, dir), ...fill(rest, root));
    continue;
  }
  if (!Array.isArray(step) && step.write && !step.use) {
    for (const root of Object.values(sides)) for (const [path, text] of step.write) write(join(root, path), text);
    continue;
  }
  const outcomes = {};
  for (const [side, root] of Object.entries(sides)) {
    let outcome;
    if (Array.isArray(step)) {
      const [name, callArgs, options = {}] = step;
      const filled = fill(callArgs, root);
      outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
      if (options.keep && outcome.value) kept[side][options.keep] = outcome.value;
      if (options.trustFile && outcome.value?.GIT_CONFIG_GLOBAL) {
        outcome.trustFile = read(outcome.value.GIT_CONFIG_GLOBAL);
      }
    } else {
      const worktrees = kept[side][step.use];
      if (!worktrees) {
        outcome = { missing: step.use };
      } else if (step.write) {
        for (const [path, text] of step.write(worktrees)) write(path, text);
        continue;
      } else if (step.exists) {
        outcome = { exists: step.exists(worktrees).map((path) => existsSync(path)) };
      } else {
        const [name, callArgs] = step.call(worktrees);
        const filled = fill(callArgs, root);
        outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
      }
    }
    outcomes[side] = mask(outcome, root);
  }
  if (!outcomes.node) continue;
  const label = Array.isArray(step) ? step[0] : (step.exists ? "exists" : step.call?.({})?.[0] ?? "step");
  const same = JSON.stringify(outcomes.node) === JSON.stringify(outcomes.native);
  if (same) passed += 1;
  else failures.push({ index, label, node: outcomes.node, native: outcomes.native });
  if (show) console.log(`${same ? "ok  " : "DIFF"} #${index} ${label} ${JSON.stringify(outcomes.node).slice(0, 160)}`);
}
native.close();

const total = passed + failures.length;
for (const failure of failures) {
  console.error(`DIFF #${failure.index} ${failure.label}\n  node:   ${JSON.stringify(failure.node)}\n  native: ${JSON.stringify(failure.native)}`);
}
console.log(`workspace parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
