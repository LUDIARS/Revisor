#!/usr/bin/env node
// Stage 5f: checks the shadow-run tool (`revisor-native shadow prepare | compare`) on a state DB the
// Node stores seeded and on real git checkouts. It checks that prepare leaves the source DB and the
// source checkouts as they were, points the copy at fresh clones, writes the Node verdicts to the
// baseline and queues a review of each PR in the copy, and that compare reports where the C++ verdict
// differs. `shadow run` would start real reviews, so it is only checked for its refusal here.
//
//   node native/tests/shadow/shadow-tool.mjs --bin <build>/revisor-native
import { spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}

const { LocalPrStore } = await load("src/state-store.mjs");
const { JobStore } = await load("src/job-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);

let failures = 0;
let passed = 0;
function check(label, condition, detail) {
  if (condition) {
    passed += 1;
    return;
  }
  failures += 1;
  console.error(`FAIL ${label}${detail === undefined ? "" : `: ${typeof detail === "string" ? detail : JSON.stringify(detail)}`}`);
}

const gitEnv = {
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
};
function git(cwd, ...gitArgs) {
  const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8", env: { ...process.env, ...gitEnv } });
  if (result.status !== 0) throw new Error(`git ${gitArgs.join(" ")} failed: ${result.stderr}`);
  return result.stdout.trim();
}
function commitFile(cwd, file, text, message) {
  writeFileSync(join(cwd, file), text);
  git(cwd, "add", file);
  git(cwd, "commit", "-q", "-m", message);
  return git(cwd, "rev-parse", "HEAD");
}
const hashOf = (path) => createHash("sha256").update(readFileSync(path)).digest("hex");

const root = mkdtempSync(join(tmpdir(), "revisor-shadow-"));
const production = join(root, "production");
mkdirSync(production);
const configEnv = { REVISOR_CONFIG_PATH: join(root, "config.json"), REVISOR_KEY_PATH: join(root, "config.key") };

function native(commandArgs, extraEnv = {}) {
  const result = spawnSync(bin, ["shadow", ...commandArgs], {
    encoding: "utf8",
    env: { ...process.env, ...configEnv, ...extraEnv },
    timeout: 120_000,
  });
  let json = null;
  try {
    json = JSON.parse(result.stdout);
  } catch {
    // A refusal prints no JSON.
  }
  return { status: result.status, stdout: result.stdout, stderr: result.stderr, json };
}

try {
  // The open PR's checkout keeps .revisor-version with skip-worktree, like a registered checkout.
  const openRepo = join(production, "open-repo");
  mkdirSync(openRepo);
  git(openRepo, "init", "-q", "-b", "main");
  writeFileSync(join(openRepo, ".revisor-version"), "1.0.0\n");
  git(openRepo, "add", ".revisor-version");
  const openBase = commitFile(openRepo, "README.md", "base\n", "base");
  git(openRepo, "update-index", "--skip-worktree", ".revisor-version");
  writeFileSync(join(openRepo, ".revisor-version"), "1.0.1\n");
  git(openRepo, "checkout", "-q", "-b", "feat/open");
  const openHead = commitFile(openRepo, "feature.txt", "open feature\n", "open feature");
  git(openRepo, "checkout", "-q", "main");

  // The merged PR's base moved past its head when it was merged.
  const mergedRepo = join(production, "merged-repo");
  mkdirSync(mergedRepo);
  git(mergedRepo, "init", "-q", "-b", "main");
  const mergedBase = commitFile(mergedRepo, "README.md", "base\n", "base");
  git(mergedRepo, "checkout", "-q", "-b", "feat/merged");
  const mergedHead = commitFile(mergedRepo, "merged.txt", "merged feature\n", "merged feature");
  git(mergedRepo, "checkout", "-q", "main");
  git(mergedRepo, "merge", "-q", "--ff-only", "feat/merged");
  git(mergedRepo, "branch", "-q", "-D", "feat/merged");

  const sourceDb = join(production, "revisor.db");
  let clock = Date.parse("2026-12-01T00:00:00.000Z");
  let sequence = 0;
  const storeOptions = (directory, dbPath) => ({
    path: dbPath,
    database: resolveDbTarget({}),
    legacyPath: join(directory, "revisor.state.json"),
    now: () => new Date(clock += 60_000).toISOString(),
    createId: () => `id-${++sequence}`,
  });
  const store = new LocalPrStore(storeOptions(production, sourceDb));
  await store.registerRepository({ repository: "Example/Open", rootPath: openRepo, baseRef: "main", testCases: [] });
  await store.registerRepository({ repository: "Example/Merged", rootPath: mergedRepo, baseRef: "main", testCases: [] });
  const review = {
    author: "author", body: "本文", baseRef: "main", ci: [{ name: "unit", conclusion: "success" }], reasons: [],
    leakage: { status: "clean" }, security: { status: "clean" },
  };
  const openPr = await store.createPullRequest({
    ...review, repository: "Example/Open", title: "審査済みの PR", status: "open", checkStatus: "test_ok",
    headRef: "feat/open", headSha: openHead, baseSha: openBase, mergeBaseSha: openBase, reviewedHeadSha: openHead,
  });
  const goneHead = await store.createPullRequest({
    ...review, repository: "Example/Open", title: "head が消えた PR", status: "open", checkStatus: "test_ok",
    headRef: "feat/gone", headSha: "9".repeat(40), baseSha: openBase, mergeBaseSha: openBase, reviewedHeadSha: "9".repeat(40),
  });
  const mergedPr = await store.createPullRequest({
    ...review, repository: "Example/Merged", title: "マージ済みの PR", status: "merged", checkStatus: "test_ok",
    headRef: "feat/merged", headSha: mergedHead, baseSha: mergedBase, mergeBaseSha: mergedBase, reviewedHeadSha: mergedHead,
  });
  const closedPr = await store.createPullRequest({
    ...review, repository: "Example/Open", title: "閉じた PR", status: "closed", checkStatus: "test_ok",
    headRef: "feat/open", headSha: openHead, baseSha: openBase, reviewedHeadSha: openHead,
  });
  // createPullRequest starts every PR queued and open: put the recorded review on afterwards.
  const settle = async (target, pr, patch) => target.updatePullRequest(pr.id, { checkStatus: "test_ok", ...patch });
  await settle(store, openPr, { reviewedHeadSha: openHead });
  await settle(store, goneHead, { reviewedHeadSha: "9".repeat(40) });
  await settle(store, mergedPr, { status: "merged", reviewedHeadSha: mergedHead, mergeCommitSha: mergedHead });
  await settle(store, closedPr, { status: "closed" });
  await store.close?.();

  const sourceHash = hashOf(sourceDb);
  const refsOf = (repo) => git(repo, "for-each-ref", "--format=%(refname) %(objectname)");
  const openRefs = refsOf(openRepo);
  const mergedRefs = refsOf(mergedRepo);

  // --- refusals ---
  const refused = (label, result, pattern) => {
    check(`${label} exits 1`, result.status === 1, result);
    check(`${label} says why`, pattern.test(result.stderr), result.stderr);
  };
  refused("missing --work", native(["prepare", "--pr", openPr.id, "--source-db", sourceDb]), /--work is required/);
  refused("missing --pr", native(["prepare", "--work", join(root, "w0"), "--source-db", sourceDb]), /--pr is required/);
  refused("missing source", native(["prepare", "--work", join(root, "w1"), "--pr", openPr.id, "--source-db", join(root, "none.db")]),
    /was not found/);
  const busy = join(root, "busy");
  mkdirSync(busy);
  writeFileSync(join(busy, "keep.txt"), "keep\n");
  refused("non-empty work", native(["prepare", "--work", busy, "--pr", openPr.id, "--source-db", sourceDb]), /not empty/);
  refused("unknown PR", native(["prepare", "--work", join(root, "w2"), "--pr", "nope", "--source-db", sourceDb]),
    /'nope' was not found in the copy/);
  refused("closed PR", native(["prepare", "--work", join(root, "w3"), "--pr", closedPr.id, "--source-db", sourceDb]),
    /only open or merged/);
  refused("unknown argument", native(["prepare", "--work", join(root, "w4"), "--bogus", "x"]), /Unknown argument/);
  refused("run before prepare", native(["run", "--work", join(root, "w5")]), /not a prepared shadow work directory/);
  refused("compare before prepare", native(["compare", "--work", join(root, "w6")]), /run `shadow prepare` first/);
  const unknown = native(["nope"]);
  check("unknown subcommand exits 2", unknown.status === 2, unknown);

  // --- prepare ---
  const work = join(root, "work");
  const prepared = native(["prepare", "--work", work, "--source-db", sourceDb,
    "--pr", openPr.id, "--pr", goneHead.id, "--pr", mergedPr.id]);
  check("prepare exits 0", prepared.status === 0, prepared);
  check("prepare queues the open and the merged PR", JSON.stringify(prepared.json?.queued) === JSON.stringify([openPr.id, mergedPr.id]),
    prepared.json);
  check("prepare skips the PR whose head is gone", prepared.json?.skipped?.length === 1 && prepared.json.skipped[0].id === goneHead.id
    && /no longer in the checkout/.test(prepared.json.skipped[0].reason), prepared.json);
  check("the source DB is unchanged", hashOf(sourceDb) === sourceHash);
  check("the open checkout's refs are unchanged", refsOf(openRepo) === openRefs);
  check("the merged checkout's refs are unchanged", refsOf(mergedRepo) === mergedRefs);
  check("the open checkout keeps its local version", readFileSync(join(openRepo, ".revisor-version"), "utf8") === "1.0.1\n");

  const openClone = join(work, "checkouts", "Example_Open");
  const mergedClone = join(work, "checkouts", "Example_Merged");
  check("the merged clone's base is back before the merge", git(mergedClone, "rev-parse", "refs/heads/main") === mergedBase);
  check("the merged clone has the head branch again", git(mergedClone, "rev-parse", "refs/heads/feat/merged") === mergedHead);
  check("the open clone has the head branch", git(openClone, "rev-parse", "refs/heads/feat/open") === openHead);
  check("the open clone keeps .revisor-version with skip-worktree",
    git(openClone, "ls-files", "-v", ".revisor-version").startsWith("S "));
  check("the open clone has the local version", readFileSync(join(openClone, ".revisor-version"), "utf8") === "1.0.1\n");

  const copyDb = join(work, "revisor.db");
  const copy = new LocalPrStore(storeOptions(work, copyDb));
  check("the copy points Example/Open at the clone", (await copy.getRepository("Example/Open"))?.rootPath === openClone);
  check("the copy points Example/Merged at the clone", (await copy.getRepository("Example/Merged"))?.rootPath === mergedClone);
  const copiedOpen = await copy.getPullRequest(openPr.id);
  const copiedMerged = await copy.getPullRequest(mergedPr.id);
  check("the open PR is queued in the copy", copiedOpen?.status === "open" && copiedOpen?.checkStatus === "queued", copiedOpen);
  check("the merged PR is open and queued in the copy", copiedMerged?.status === "open" && copiedMerged?.checkStatus === "queued",
    copiedMerged);
  check("nothing of the Node review is kept for reuse", copiedOpen?.reviewedHeadSha === null && (copiedOpen?.reusedStages ?? []).length === 0,
    copiedOpen);
  const jobs = new JobStore({ ...storeOptions(work, copyDb), legacyPath: join(work, "revisor.jobs.json") });
  const jobState = await jobs.state();
  check("two review jobs are queued in the copy", jobState.queued === 2, jobState);
  await jobs.close?.();

  const baseline = JSON.parse(readFileSync(join(work, "baseline.json"), "utf8"));
  check("the baseline holds the three selected PRs", baseline.pullRequests.length === 3, baseline.pullRequests.map((entry) => entry.id));
  check("the baseline keeps the Node verdict", baseline.pullRequests.find((entry) => entry.id === mergedPr.id)?.record?.checkStatus === "test_ok"
    && baseline.pullRequests.find((entry) => entry.id === mergedPr.id)?.status === "merged");

  // --- compare: a pending review, then the C++ verdicts written into the copy ---
  const pendingReport = native(["compare", "--work", work]);
  check("compare with reviews still queued exits 0", pendingReport.status === 0, pendingReport);
  check("compare counts the queued reviews as pending", pendingReport.json?.totals?.pending === 2
    && pendingReport.json?.totals?.skipped === 1, pendingReport.json);

  await copy.updatePullRequest(openPr.id, {
    checkStatus: "test_ok", reviewedHeadSha: openHead, ci: [{ name: "unit", conclusion: "success" }], reasons: [],
    leakage: { status: "clean" }, security: { status: "clean" },
  });
  await copy.updatePullRequest(mergedPr.id, {
    checkStatus: "action_required", reviewedHeadSha: mergedHead, ci: [{ name: "unit", conclusion: "failure" }],
    reasons: ["unit が失敗しました"], leakage: { status: "clean" }, security: { status: "clean" },
  });
  await copy.close?.();

  const report = native(["compare", "--work", work]);
  check("compare with a different verdict exits 3", report.status === 3, report);
  check("compare counts one same and one different", report.json?.totals?.same === 1 && report.json?.totals?.different === 1
    && report.json?.totals?.pending === 0, report.json?.totals);
  const differentRow = report.json?.pullRequests?.find((row) => row.id === mergedPr.id);
  check("the different row names what differs", JSON.stringify(differentRow?.differences) === JSON.stringify(["checkStatus", "ci", "reasons"]),
    differentRow);
  check("the same row has no difference", report.json?.pullRequests?.find((row) => row.id === openPr.id)?.differences?.length === 0,
    report.json?.pullRequests);
  check("compare writes report.json", JSON.parse(readFileSync(join(work, "report.json"), "utf8")).totals.different === 1);

  // --- prepare with the source taken from REVISOR_DB_PATH ---
  const fromEnv = native(["prepare", "--work", join(root, "from-env"), "--pr", openPr.id], { REVISOR_DB_PATH: sourceDb });
  check("prepare reads REVISOR_DB_PATH when --source-db is not given", fromEnv.status === 0
    && JSON.stringify(fromEnv.json?.queued) === JSON.stringify([openPr.id]), fromEnv);
  check("the source DB is still unchanged", hashOf(sourceDb) === sourceHash);

  // --- run on a copy whose queue is empty: the worker starts on the copy and finds nothing ---
  const idle = join(root, "idle");
  const idlePrepared = native(["prepare", "--work", idle, "--source-db", sourceDb, "--pr", goneHead.id]);
  check("prepare with nothing to review exits 0", idlePrepared.status === 0 && idlePrepared.json?.queued?.length === 0, idlePrepared);
  const idleRun = native(["run", "--work", idle]);
  check("run drains the copy's empty queue", idleRun.status === 0 && /0 review\(s\) completed/.test(idleRun.stdout), idleRun);
  check("run leaves the source DB unchanged", hashOf(sourceDb) === sourceHash);

  // --- a merged PR must be alone from its repository ---
  const twoFromMerged = await (async () => {
    const extra = new LocalPrStore(storeOptions(production, join(root, "extra.db")));
    await extra.registerRepository({ repository: "Example/Merged", rootPath: mergedRepo, baseRef: "main", testCases: [] });
    const first = await extra.createPullRequest({ ...review, repository: "Example/Merged", title: "a", status: "merged",
      checkStatus: "test_ok", headRef: "feat/merged", headSha: mergedHead, mergeBaseSha: mergedBase });
    const second = await extra.createPullRequest({ ...review, repository: "Example/Merged", title: "b", status: "open",
      checkStatus: "test_ok", headRef: "feat/b", headSha: mergedHead, mergeBaseSha: mergedBase });
    await extra.updatePullRequest(first.id, { status: "merged", checkStatus: "test_ok" });
    await extra.close?.();
    return native(["prepare", "--work", join(root, "two"), "--source-db", join(root, "extra.db"), "--pr", first.id, "--pr", second.id]);
  })();
  refused("a merged PR with another from its repository", twoFromMerged, /must be the only PR/);
} finally {
  rmSync(root, { recursive: true, force: true });
}

console.log(`shadow tool: ${passed} passed, ${failures} failed`);
process.exit(failures === 0 ? 0 : 1);
