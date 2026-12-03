import assert from "node:assert/strict";
import { mkdir, mkdtemp, readFile, unlink, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { allowsMergeIndexLockRecovery } from "../src/local-merge.mjs";
import { recoverMergeIndexLock } from "../src/merge-repository.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

async function fixture(t) {
  const root = await mkdtemp(join(tmpdir(), "revisor-merge-lock-"));
  t.after(() => removeFixture(root));
  const rootPath = join(root, "clone");
  const registeredRootPath = join(root, "source");
  const repository = { rootPath, registeredRootPath };
  await mkdir(join(rootPath, ".git"), { recursive: true });
  const indexLock = join(rootPath, ".git", "index.lock");
  const options = { platform: "win32", env: { LOCALAPPDATA: root } };
  return { root, repository, options, indexLock };
}

test("calls the installed Structor with the isolated repository and its default lock age", async (t) => {
  const { root, repository, options, indexLock } = await fixture(t);
  await writeFile(indexLock, "old lock");
  const invocations = [];
  const removed = await recoverMergeIndexLock(repository, {
    ...options,
    env: { ...options.env, Path: "C:\\Git\\cmd", TEST_SECRET: "not forwarded" },
    execute: async (invocation) => {
      invocations.push(invocation);
      await unlink(indexLock);
      return {
        ok: true,
        stdout: JSON.stringify({ ok: true, operation: "lock clear", result: { removed: [{ path: indexLock }] } }),
      };
    },
  });
  assert.equal(removed, true);
  assert.deepEqual(invocations.map(({ command, args, cwd }) => ({ command, args, cwd })), [{
    command: join(root, "Structor", "bin", "structor.exe"),
    args: ["--json", "lock", "clear", repository.rootPath],
    cwd: repository.rootPath,
  }]);
  assert.deepEqual(invocations[0].env, { ...options.env, Path: "C:\\Git\\cmd" });
});

test("stops with the Structor refusal and leaves a recent lock in place", async (t) => {
  const { repository, options, indexLock } = await fixture(t);
  await writeFile(indexLock, "recent lock");
  await assert.rejects(recoverMergeIndexLock(repository, {
    ...options,
    execute: async () => ({
      ok: false,
      stdout: JSON.stringify({
        ok: false,
        error: { code: "lock_too_recent", message: "the lock was written less than 300 seconds ago" },
      }),
    }),
  }), /lock_too_recent: the lock was written less than 300 seconds ago/);
  assert.equal(await readFile(indexLock, "utf8"), "recent lock");
});

test("stops if Structor reports success and the index lock remains", async (t) => {
  const { repository, options, indexLock } = await fixture(t);
  await writeFile(indexLock, "lock");
  await assert.rejects(recoverMergeIndexLock(repository, {
    ...options,
    execute: async () => ({
      ok: true,
      stdout: JSON.stringify({ ok: true, operation: "lock clear", result: { removed: [] } }),
    }),
  }), /index\.lock is still present/);
});

test("does not run Structor without a Windows lock in an independent clone", async (t) => {
  const { repository, options, indexLock } = await fixture(t);
  const execute = async () => assert.fail("unexpected lock clear");
  assert.equal(await recoverMergeIndexLock(repository, { ...options, execute }), false);
  await writeFile(indexLock, "lock");
  assert.equal(await recoverMergeIndexLock(repository, { ...options, execute, platform: "linux" }), false);
  assert.equal(await recoverMergeIndexLock({
    ...repository, registeredRootPath: repository.rootPath,
  }, { ...options, execute }), false);
});

test("allows recovery only for a normal auto-merge of the reviewed head", () => {
  const pullRequest = { status: "open", checkStatus: "test_ok", reviewedHeadSha: "a".repeat(40) };
  const input = { autoMerge: true, headSha: pullRequest.reviewedHeadSha.toUpperCase(), pullRequest };
  assert.equal(allowsMergeIndexLockRecovery(input), true);
  for (const override of [
    { autoMerge: false },
    { bypass: { reason: "system unavailable" } },
    { allowSystemFailureOverride: true },
    { headSha: "b".repeat(40) },
    { pullRequest: { ...pullRequest, checkStatus: "failed" } },
    { pullRequest: { ...pullRequest, status: "closed" } },
    { pullRequest: { ...pullRequest, reviewedHeadSha: null } },
  ]) {
    assert.equal(allowsMergeIndexLockRecovery({ ...input, ...override }), false);
  }
});
