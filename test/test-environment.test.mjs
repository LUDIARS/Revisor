import assert from "node:assert/strict";
import test from "node:test";
import { runRegisteredTests } from "../src/ci.mjs";
import { registeredTestEnvironment } from "../src/test-environment.mjs";

test("drops the settings that make npm skip devDependencies and keeps the rest", () => {
  const env = {
    PATH: "C:\bin",
    NODE_ENV: "production",
    npm_config_production: "true",
    NPM_CONFIG_OMIT: "dev optional",
    npm_config_only: "prod",
    npm_config_cache: "C:\cache",
  };
  assert.deepEqual(registeredTestEnvironment(env), { PATH: "C:\bin", npm_config_cache: "C:\cache" });
  assert.equal(env.NODE_ENV, "production", "the worker's own environment is not changed");
});

test("keeps a NODE_ENV other than production and an omit without dev", () => {
  assert.deepEqual(
    registeredTestEnvironment({ NODE_ENV: "test", npm_config_omit: "optional" }),
    { NODE_ENV: "test", npm_config_omit: "optional" },
  );
  assert.deepEqual(registeredTestEnvironment(undefined), {});
});

test("registered test cases run without the production setting so their preparation installs dev tools", async () => {
  const seen = [];
  await runRegisteredTests({
    worktreePath: process.cwd(),
    testCases: [{ name: "setup-build", command: "node", args: [], cwd: "." }],
    env: { PATH: "x", NODE_ENV: "production" },
    execute: async (spec) => { seen.push(spec.env); return { ok: true, exitCode: 0 }; },
  });
  assert.equal(seen.length, 1);
  assert.equal(seen[0].NODE_ENV, undefined);
  assert.equal(seen[0].PATH, "x");
});

// 審査対象のコードへ、ワーカーの「状態 DB に触ってよい」印を引き継がない
// (spec/feature/db-access-boundary.md)。
// 審査ホストの merge repository の置き場所を引き継ぐと、 審査対象のテストの fixture が
// 本番の置き場所に作られ、 前回の fixture や本番の clone とぶつかる。
test("does not hand the review host's merge repositories root to registered tests", async () => {
  assert.deepEqual(
    registeredTestEnvironment({
      PATH: "x",
      REVISOR_MERGE_REPOSITORIES_ROOT: "D:/RevisorData/merge-repositories",
      revisor_merge_repositories_root: "D:/RevisorData/merge-repositories",
    }),
    { PATH: "x" },
  );
  const seen = [];
  await runRegisteredTests({
    worktreePath: process.cwd(),
    testCases: [{ name: "unit", command: "node", args: [], cwd: "." }],
    env: { PATH: "x", REVISOR_MERGE_REPOSITORIES_ROOT: "D:/RevisorData/merge-repositories" },
    execute: async (spec) => { seen.push(spec.env); return { ok: true, exitCode: 0 }; },
  });
  assert.equal(seen[0].REVISOR_MERGE_REPOSITORIES_ROOT, undefined);
});

test("does not hand the worker's DB role to registered tests", () => {
  assert.deepEqual(
    registeredTestEnvironment({ PATH: "x", REVISOR_DB_ROLE: "worker", revisor_db_role: "worker" }),
    { PATH: "x" },
  );
});
