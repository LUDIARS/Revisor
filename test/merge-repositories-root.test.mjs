import assert from "node:assert/strict";
import { join, resolve } from "node:path";
import test from "node:test";
import {
  MERGE_REPOSITORIES_ROOT_ENV,
  applyMergeRepositoriesRootSetting,
  resolveMergeRepositoriesRoot,
  resolveMergeRepositoryPath,
} from "../src/merge-repository.mjs";

const repository = { repository: "MELPOT/Product", rootPath: resolve("source", "Product") };
const statePath = resolve("state", "revisor.db");

test("merge repositories stay beside the state database by default", () => {
  assert.equal(
    resolveMergeRepositoriesRoot(statePath, {}),
    join(resolve("state"), "merge-repositories"),
  );
  assert.equal(
    resolve(resolveMergeRepositoryPath({ repository, statePath, env: {} }), ".."),
    join(resolve("state"), "merge-repositories"),
  );
});

test("the environment moves every merge repository to the configured root", () => {
  const root = resolve("data", "merge-repositories");
  const env = { [MERGE_REPOSITORIES_ROOT_ENV]: ` ${root} ` };
  assert.equal(resolveMergeRepositoriesRoot(statePath, env), root);
  const path = resolveMergeRepositoryPath({ repository, statePath, env });
  assert.equal(resolve(path, ".."), root);
  assert.match(path, /melpot-product-[0-9a-f]{12}$/u);
});

test("a relative root is refused instead of resolving against the review cwd", () => {
  assert.throws(
    () => resolveMergeRepositoriesRoot(statePath, { [MERGE_REPOSITORIES_ROOT_ENV]: "merge-repositories" }),
    /must be an absolute path/u,
  );
});

test("the state path is still required", () => {
  assert.throws(() => resolveMergeRepositoriesRoot("", {}), /state path is required/u);
});

test("the setting fills the environment only when the environment is unset", () => {
  const configured = resolve("data", "merge-repositories");
  const env = {};
  applyMergeRepositoriesRootSetting(env, { mergeRepositoriesRoot: configured });
  assert.equal(env[MERGE_REPOSITORIES_ROOT_ENV], configured);

  const explicit = { [MERGE_REPOSITORIES_ROOT_ENV]: resolve("explicit") };
  applyMergeRepositoriesRootSetting(explicit, { mergeRepositoriesRoot: configured });
  assert.equal(explicit[MERGE_REPOSITORIES_ROOT_ENV], resolve("explicit"));

  const empty = {};
  applyMergeRepositoriesRootSetting(empty, { mergeRepositoriesRoot: "" });
  assert.equal(MERGE_REPOSITORIES_ROOT_ENV in empty, false);
});
