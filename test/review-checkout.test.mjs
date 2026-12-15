import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { validateRepositoryRegistration } from "../src/local-contracts.mjs";
import { repositoryFiles } from "../src/praesidium/files.mjs";
import { worktreeSource } from "../src/native-deps/tree-source.mjs";
import {
  materializedTrackedPaths,
  reviewCheckoutMode,
  validateReviewCheckout,
} from "../src/review-checkout.mjs";
import { cleanupWorktrees, NO_LFS_FILTER_ARGS, prepareLocalWorktrees } from "../src/workspace.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

function git(repoPath, ...args) {
  const result = spawnSync("git", [...NO_LFS_FILTER_ARGS, "-C", repoPath, ...args], {
    encoding: "utf8",
    windowsHide: true,
  });
  if (result.status !== 0) throw new Error(result.stderr || result.stdout);
  return result.stdout.trim();
}

function readText(path) {
  return readFileSync(path, "utf8").replace(/\r\n/g, "\n");
}

function write(repoPath, path, content) {
  const target = join(repoPath, path);
  mkdirSync(join(target, ".."), { recursive: true });
  writeFileSync(target, content, "utf8");
}

// 直下のファイル 1 つ、 変更されない深いファイル、 PR で変わる深いファイル、 PR で消えるファイル。
function sparseFixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-sparse-"));
  const repoPath = join(directory, "Product");
  const init = spawnSync("git", ["init", repoPath], { encoding: "utf8", windowsHide: true });
  if (init.status !== 0) throw new Error(init.stderr || init.stdout);
  git(repoPath, "checkout", "-b", "main");
  git(repoPath, "config", "user.name", "Test");
  git(repoPath, "config", "user.email", "test@example.invalid");
  write(repoPath, "manifest.json", "{}\n");
  write(repoPath, "Assets/Big/untouched.txt", "large asset\n");
  write(repoPath, "Packages/manifest.json", "{\"a\":1}\n");
  write(repoPath, "Assets/Old/removed.txt", "gone soon\n");
  git(repoPath, "add", ".");
  git(repoPath, "commit", "-m", "base");
  git(repoPath, "checkout", "-b", "feat/local");
  write(repoPath, "Packages/manifest.json", "{\"a\":2}\n");
  git(repoPath, "rm", "-q", "Assets/Old/removed.txt");
  git(repoPath, "commit", "-am", "feature");
  git(repoPath, "checkout", "main");
  return { directory, repoPath, headSha: git(repoPath, "rev-parse", "refs/heads/feat/local") };
}

function request(fixture, overrides = {}) {
  return {
    rootPath: fixture.repoPath,
    reviewRootPath: fixture.repoPath,
    headRef: "feat/local",
    baseRef: "main",
    headSha: fixture.headSha,
    reviewCheckout: "sparse",
    ...overrides,
  };
}

test("review_checkout accepts full and sparse, and leaves an unset value unset", () => {
  assert.equal(validateReviewCheckout(undefined), null);
  assert.equal(validateReviewCheckout(null), null);
  assert.equal(validateReviewCheckout("full"), "full");
  assert.equal(validateReviewCheckout("sparse"), "sparse");
  assert.throws(() => validateReviewCheckout("partial"), /review_checkout must be one of full, sparse/);
  assert.equal(reviewCheckoutMode({}), "full");
  assert.equal(reviewCheckoutMode({ reviewCheckout: "sparse" }), "sparse");
});

test("a registration keeps review_checkout only when it is given", () => {
  const body = {
    repository: "LUDIARS/Product",
    root_path: join(tmpdir(), "Product"),
    test_cases: [{ name: "check", command: "git", args: ["status"] }],
  };
  assert.equal("reviewCheckout" in validateRepositoryRegistration(body), false);
  assert.equal(validateRepositoryRegistration({ ...body, review_checkout: "sparse" }).reviewCheckout, "sparse");
  assert.throws(() => validateRepositoryRegistration({ ...body, review_checkout: "lazy" }), /review_checkout/);
});

test("the tagged listing drops skip-worktree paths only", () => {
  assert.deepEqual(
    materializedTrackedPaths("H a.txt\0S big/b.bin\0C c.txt\0M d.txt\0"),
    ["a.txt", "c.txt", "d.txt"],
  );
});

test("a sparse review writes only the changed and top-level files and stays clean", async () => {
  const fixture = sparseFixture();
  let worktrees = null;
  try {
    worktrees = await prepareLocalWorktrees(request(fixture));
    assert.equal(worktrees.checkout, "sparse");
    const head = worktrees.head;
    assert.equal(readText(join(head, "Packages/manifest.json")), "{\"a\":2}\n");
    assert.equal(existsSync(join(head, "manifest.json")), true);
    assert.equal(existsSync(join(head, "Assets/Big/untouched.txt")), false);
    assert.equal(existsSync(join(head, "Assets/Old/removed.txt")), false);
    // Git still sees the whole tree: nothing is reported deleted or modified.
    assert.equal(git(head, "status", "--porcelain"), "");
    assert.equal(git(head, "ls-files", "Assets/Big/untouched.txt"), "Assets/Big/untouched.txt");
    // The base side carries the file the PR removes, and the same unchanged files stay unwritten.
    const base = worktrees.base;
    assert.equal(readText(join(base, "Assets/Old/removed.txt")), "gone soon\n");
    assert.equal(readText(join(base, "Packages/manifest.json")), "{\"a\":1}\n");
    assert.equal(existsSync(join(base, "Assets/Big/untouched.txt")), false);
    assert.equal(git(base, "status", "--porcelain"), "");
    // The scanners that read every listed file see only what is on disk.
    assert.deepEqual(repositoryFiles(head).sort(), ["Packages/manifest.json", "manifest.json"]);
    assert.deepEqual((await worktreeSource(head).files()).sort(), ["Packages/manifest.json", "manifest.json"]);
    // The registered checkout's config is not touched (no sparse-checkout extension).
    assert.equal(spawnSync("git", ["-C", fixture.repoPath, "config", "--get", "core.sparseCheckout"]).status, 1);
  } finally {
    if (worktrees) await cleanupWorktrees(fixture.repoPath, worktrees);
    removeFixture(fixture.directory);
  }
});

test("a full review still checks out every file", async () => {
  const fixture = sparseFixture();
  let worktrees = null;
  try {
    worktrees = await prepareLocalWorktrees(request(fixture, { reviewCheckout: "full" }));
    assert.equal(worktrees.checkout, undefined);
    assert.equal(existsSync(join(worktrees.head, "Assets/Big/untouched.txt")), true);
    assert.equal(repositoryFiles(worktrees.head).includes("Assets/Big/untouched.txt"), true);
  } finally {
    if (worktrees) await cleanupWorktrees(fixture.repoPath, worktrees);
    removeFixture(fixture.directory);
  }
});
