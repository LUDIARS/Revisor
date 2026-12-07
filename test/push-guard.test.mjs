import assert from "node:assert/strict";
import {
  mkdtempSync,
  mkdirSync,
  readFileSync,
  writeFileSync,
  rmSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { spawnSync } from "node:child_process";
import test from "node:test";
import { guardMainPush, installPushGuard } from "../src/push-guard.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

function git(repoPath, ...args) {
  const result = spawnSync("git", ["-c", "core.hooksPath=" + join(repoPath, ".git", "hooks"), "-C", repoPath, ...args], {
    encoding: "utf8",
    windowsHide: true,
  });
  if (result.status !== 0) throw new Error(result.stderr || result.stdout);
  return result.stdout.trim();
}

function fixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-push-guard-"));
  const repoPath = join(directory, "Product");
  const init = spawnSync("git", ["init", repoPath], {
    encoding: "utf8",
    windowsHide: true,
  });
  if (init.status !== 0) throw new Error(init.stderr || init.stdout);
  git(repoPath, "checkout", "-b", "main");
  git(repoPath, "config", "user.name", "Test");
  git(repoPath, "config", "user.email", "test@example.invalid");
  writeFileSync(join(repoPath, "safe.txt"), "safe\n", "utf8");
  git(repoPath, "add", "safe.txt");
  git(repoPath, "commit", "-m", "base");
  return { directory, repoPath, baseSha: git(repoPath, "rev-parse", "HEAD") };
}

test("scans a detached commit refspec, blocks leakage, then accepts the amended commit", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    writeFileSync(
      join(state.repoPath, "config.js"),
      `const token = "${"gh" + "p_"}abcdefghijklmnopqrstuvwxyz123456";\n`,
      "utf8",
    );
    git(state.repoPath, "add", "config.js");
    git(state.repoPath, "commit", "-m", "unsafe");
    const unsafeSha = git(state.repoPath, "rev-parse", "HEAD");
    const unsafe = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `${unsafeSha} ${unsafeSha} refs/heads/main ${state.baseSha}\n`,
      authorizedPublication: true,
    });
    assert.equal(unsafe.allowed, false);
    assert.equal(unsafe.amendRequired, true);
    assert.equal((await store.getRepository("LUDIARS/Product")).pushGuard.status, "amend_required");

    writeFileSync(join(state.repoPath, "config.js"), "const token = process.env.TOKEN;\n", "utf8");
    git(state.repoPath, "add", "config.js");
    git(state.repoPath, "commit", "--amend", "--no-edit");
    const amendedSha = git(state.repoPath, "rev-parse", "HEAD");
    const safe = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `${amendedSha} ${amendedSha} refs/heads/main ${state.baseSha}\n`,
      authorizedPublication: true,
    });
    assert.equal(safe.allowed, true);
    assert.equal((await store.getRepository("LUDIARS/Product")).pushGuard.status, "safe");
  } finally {
    removeFixture(state.directory);
  }
});

test("blocks every non-main branch update before it reaches a remote", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    const result = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `refs/heads/feat/private ${state.baseSha} refs/heads/feat/private ${
        "0".repeat(40)
      }\n`,
    });
    assert.equal(result.allowed, false);
    assert.equal(result.amendRequired, false);
    assert.deepEqual(result.blockedRefs, ["refs/heads/feat/private"]);
    assert.equal(
      (await store.getRepository("LUDIARS/Product")).pushGuard.status,
      "branch_push_blocked",
    );
  } finally {
    removeFixture(state.directory);
  }
});

test("blocks a direct release-tag push outside Revisor publication", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    const result = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `refs/tags/v0.1.0 ${state.baseSha} refs/tags/v0.1.0 ${"0".repeat(40)}\n`,
    });
    assert.equal(result.allowed, false);
    assert.equal(result.publicationRequired, true);
  } finally {
    removeFixture(state.directory);
  }
});

test("installs a managed pre-push hook without overwriting an existing hook", async () => {
  const state = fixture();
  try {
    const hookPath = await installPushGuard({
      repoPath: state.repoPath,
      cliPath: "E:/Document/Ars/Revisor/src/cli.mjs",
      statePath: join(state.directory, "state.json"),
      nodePath: "C:/Program Files/nodejs/node.exe",
    });
    assert.match(readFileSync(hookPath, "utf8"), /LUDIARS Revisor managed pre-push hook/);
    assert.equal(await installPushGuard({
      repoPath: state.repoPath,
      cliPath: "E:/Document/Ars/Revisor/src/cli.mjs",
      statePath: join(state.directory, "state.json"),
      nodePath: "C:/Program Files/nodejs/node.exe",
    }), hookPath);
    writeFileSync(hookPath, "#!/bin/sh\necho custom\n", "utf8");
    await assert.rejects(() => installPushGuard({
      repoPath: state.repoPath,
      cliPath: "cli.mjs",
      statePath: "state.json",
    }), /was not overwritten/);
  } finally {
    removeFixture(state.directory);
  }
});

test("resolves executable global hooks without injected config and removes stale proxies", async () => {
  const state = fixture();
  // installPushGuard は一時ディレクトリ配下の元 hook を拒否するので、fixture (tmpdir) の外に置く
  const globalHooks = join(process.cwd(), "test", `.scratch-global-hooks-${process.pid}`);
  const oldEnv = { ...process.env };
  try {
    mkdirSync(globalHooks, { recursive: true });
    process.env.GIT_CONFIG_GLOBAL = join(state.directory, "global.gitconfig");
    writeFileSync(join(globalHooks, "post-commit"), "#!/bin/sh\nexit 0\n", { encoding: "utf8", mode: 0o755 });
    git(state.repoPath, "config", "--global", "core.hooksPath", globalHooks);
    process.env.GIT_CONFIG_COUNT = "1";
    process.env.GIT_CONFIG_KEY_0 = "core.hooksPath";
    process.env.GIT_CONFIG_VALUE_0 = join(state.directory, "concordia-session-hooks");
    const hookPath = await installPushGuard({ repoPath: state.repoPath, cliPath: "cli.mjs", statePath: join(state.directory, "state.json") });
    const managed = join(state.repoPath, ".git", "revisor-hooks");
    assert.match(readFileSync(join(managed, "post-commit"), "utf8"), /if \[ -x/);
    writeFileSync(join(managed, "stale-hook"), "#!/bin/sh\n", "utf8");
    await installPushGuard({ repoPath: state.repoPath, cliPath: "cli.mjs", statePath: join(state.directory, "state.json") });
    assert.throws(() => readFileSync(join(managed, "stale-hook"), "utf8"));
    assert.match(readFileSync(hookPath, "utf8"), /Revisor original pre-push: null/);
  } finally {
    for (const key of Object.keys(process.env)) if (!(key in oldEnv)) delete process.env[key];
    Object.assign(process.env, oldEnv);
    removeFixture(state.directory);
    rmSync(globalHooks, { recursive: true, force: true });
  }
});

test("認可されたブランチ送出は通し、base の認可までは広げない", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    git(state.repoPath, "checkout", "-b", "feat/thing");
    writeFileSync(join(state.repoPath, "feature.txt"), "safe feature\n", "utf8");
    git(state.repoPath, "add", "feature.txt");
    git(state.repoPath, "commit", "-m", "feature");
    const headSha = git(state.repoPath, "rev-parse", "HEAD");

    const branch = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `refs/heads/feat/thing ${headSha} refs/heads/feat/thing ${"0".repeat(40)}\n`,
      authorizedBranchPublication: true,
    });
    assert.equal(branch.allowed, true);
    assert.deepEqual(branch.blockedRefs ?? [], []);
    assert.ok(branch.scannedAddedLines > 0);

    // ブランチ送出の認可は base 送出の認可ではない。
    const base = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `${headSha} ${headSha} refs/heads/main ${state.baseSha}\n`,
      authorizedBranchPublication: true,
    });
    assert.equal(base.allowed, false);
    assert.equal(base.publicationRequired, true);
  } finally {
    removeFixture(state.directory);
  }
});

test("新規ブランチは tip だけでなく分岐点まで遡って漏洩を見る", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    git(state.repoPath, "checkout", "-b", "feat/leaky");
    // 秘密は途中のコミットで入り、 tip では別ファイルしか触らない。
    writeFileSync(
      join(state.repoPath, "config.js"),
      `const token = "${"gh" + "p_"}abcdefghijklmnopqrstuvwxyz123456";\n`,
      "utf8",
    );
    git(state.repoPath, "add", "config.js");
    git(state.repoPath, "commit", "-m", "unsafe middle");
    writeFileSync(join(state.repoPath, "readme.txt"), "docs\n", "utf8");
    git(state.repoPath, "add", "readme.txt");
    git(state.repoPath, "commit", "-m", "safe tip");
    const headSha = git(state.repoPath, "rev-parse", "HEAD");

    const result = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `refs/heads/feat/leaky ${headSha} refs/heads/feat/leaky ${"0".repeat(40)}\n`,
      authorizedBranchPublication: true,
    });
    assert.equal(result.allowed, false);
    assert.equal(result.amendRequired, true);
    assert.ok(result.findings.length > 0);
  } finally {
    removeFixture(state.directory);
  }
});

test("途中で削除された秘密も送出履歴に残るため拒む", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: state.repoPath,
    baseRef: "main",
    testCases: [{ name: "unit" }],
  });
  try {
    git(state.repoPath, "checkout", "-b", "feat/removed-secret");
    writeFileSync(
      join(state.repoPath, "config.js"),
      `const token = "${"gh" + "p_"}abcdefghijklmnopqrstuvwxyz123456";\n`,
      "utf8",
    );
    git(state.repoPath, "add", "config.js");
    git(state.repoPath, "commit", "-m", "unsafe middle");
    writeFileSync(join(state.repoPath, "config.js"), "const token = process.env.TOKEN;\n", "utf8");
    git(state.repoPath, "add", "config.js");
    git(state.repoPath, "commit", "-m", "remove secret");
    const headSha = git(state.repoPath, "rev-parse", "HEAD");

    const result = await guardMainPush({
      repoPath: state.repoPath,
      statePath,
      input: `refs/heads/feat/removed-secret ${headSha} refs/heads/feat/removed-secret ${"0".repeat(40)}\n`,
      authorizedBranchPublication: true,
    });
    assert.equal(result.allowed, false);
    assert.equal(result.amendRequired, true);
    assert.ok(result.findings.length > 0);
  } finally {
    removeFixture(state.directory);
  }
});


for (const selection of [
  { name: "explicit github", workflow: "github", env: {} },
  { name: "org github", env: { REVISOR_ORG_WORKFLOWS: "MELPOT=github" } },
]) {
  test(selection.name + " allows ordinary branch/base/tag pushes and still scans history", async () => {
    const state = fixture();
    const statePath = join(state.directory, "state.json");
    const store = new LocalPrStore({ path: statePath });
    await store.registerRepository({ repository: "MELPOT/Product", rootPath: state.repoPath,
      baseRef: "main", testCases: [{ name: "unit" }],
      ...(selection.workflow ? { workflow: selection.workflow } : {}) });
    try {
      git(state.repoPath, "checkout", "-b", "feat/ordinary");
      writeFileSync(join(state.repoPath, "feature.txt"), "safe feature\n", "utf8");
      git(state.repoPath, "add", "feature.txt");
      git(state.repoPath, "commit", "-m", "feature");
      const safeSha = git(state.repoPath, "rev-parse", "HEAD");
      const refs = ["refs/heads/feat/ordinary", "refs/heads/main", "refs/tags/v1.0.0"];
      const check = (sha, ref) => guardMainPush({ repoPath: state.repoPath, statePath,
        env: selection.env, authorizedPublication: false, authorizedBranchPublication: false,
        input: ["HEAD", sha, ref, ref === "refs/heads/main" ? state.baseSha : "0".repeat(40)].join(" ") + "\n" });
      for (const ref of refs) {
        const result = await check(safeSha, ref);
        assert.equal(result.allowed, true, ref);
        assert.ok(result.scannedAddedLines > 0, ref);
      }
      writeFileSync(join(state.repoPath, "config.js"),
        'const token = "' + "gh" + 'p_abcdefghijklmnopqrstuvwxyz123456";\n', "utf8");
      git(state.repoPath, "add", "config.js");
      git(state.repoPath, "commit", "-m", "unsafe middle");
      writeFileSync(join(state.repoPath, "config.js"), "const token = process.env.TOKEN;\n", "utf8");
      git(state.repoPath, "add", "config.js");
      git(state.repoPath, "commit", "-m", "remove secret");
      const unsafeSha = git(state.repoPath, "rev-parse", "HEAD");
      for (const ref of refs) {
        const result = await check(unsafeSha, ref);
        assert.equal(result.allowed, false, ref);
        assert.equal(result.amendRequired, true, ref);
      }
    } finally { removeFixture(state.directory); }
  });
}

test("explicit Revisor workflow overrides the GitHub org default in the hook", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({ repository: "MELPOT/Product", rootPath: state.repoPath,
    baseRef: "main", workflow: "revisor", testCases: [{ name: "unit" }] });
  try {
    const result = await guardMainPush({ repoPath: state.repoPath, statePath,
      env: { REVISOR_ORG_WORKFLOWS: "MELPOT=github" },
      authorizedPublication: false, authorizedBranchPublication: false,
      input: ["HEAD", state.baseSha, "refs/heads/feat/private", "0".repeat(40)].join(" ") + "\n" });
    assert.equal(result.allowed, false);
    assert.deepEqual(result.blockedRefs, ["refs/heads/feat/private"]);
  } finally { removeFixture(state.directory); }
});

for (const surface of ["subject", "body"]) {
  test(`blocks a secret in the ${surface} of an earlier outgoing commit`, async () => {
    const state = fixture();
    const statePath = join(state.directory, "state.json");
    const store = new LocalPrStore({ path: statePath });
    await store.registerRepository({ repository: "LUDIARS/Product", rootPath: state.repoPath, baseRef: "main", testCases: [{ name: "unit" }] });
    try {
      const secret = "gh" + "p_" + "abcdefghijklmnopqrstuvwxyz123456";
      git(state.repoPath, "commit", "--allow-empty", "-m", surface === "subject" ? secret : "safe subject", ...(surface === "body" ? ["-m", secret] : []));
      const leakySha = git(state.repoPath, "rev-parse", "HEAD");
      git(state.repoPath, "commit", "--allow-empty", "-m", "safe later message");
      const headSha = git(state.repoPath, "rev-parse", "HEAD");
      const result = await guardMainPush({ repoPath: state.repoPath, statePath, input: `${headSha} ${headSha} refs/heads/main ${state.baseSha}\n`, authorizedPublication: true });
      assert.equal(result.allowed, false);
      assert.equal(result.amendRequired, true);
      assert.ok(result.findings.some(f => f.rule === "github-token" && f.path === `commit/${leakySha}/message`));
      assert.ok(!JSON.stringify(result).includes(secret));
      assert.ok(!JSON.stringify(await store.getRepository("LUDIARS/Product")).includes(secret));
    } finally { removeFixture(state.directory); }
  });
}

for (const remoteRef of ["refs/heads/main", "refs/heads/feature", "refs/tags/v1.0.0"]) {
  test(`new ${remoteRef} scans inherited commit messages, including the root`, async () => {
    const state = fixture();
    const statePath = join(state.directory, "state.json");
    const store = new LocalPrStore({ path: statePath });
    await store.registerRepository({ repository: "LUDIARS/Product", rootPath: state.repoPath, baseRef: "main", testCases: [{ name: "unit" }] });
    try {
      const secret = "gh" + "p_" + "abcdefghijklmnopqrstuvwxyz123456";
      git(state.repoPath, "commit", "--amend", "-m", "base", "-m", secret);
      const headSha = git(state.repoPath, "rev-parse", "HEAD");
      const result = await guardMainPush({ repoPath: state.repoPath, statePath, input: `${headSha} ${headSha} ${remoteRef} ${"0".repeat(40)}\n`, authorizedPublication: true, authorizedBranchPublication: true });
      assert.equal(result.allowed, false);
      assert.equal(result.amendRequired, true);
      git(state.repoPath, "commit", "--amend", "-m", "safe base");
      const safeSha = git(state.repoPath, "rev-parse", "HEAD");
      const safe = await guardMainPush({ repoPath: state.repoPath, statePath, input: `${safeSha} ${safeSha} ${remoteRef} ${"0".repeat(40)}\n`, authorizedPublication: true, authorizedBranchPublication: true });
      assert.equal(safe.allowed, true);
    } finally { removeFixture(state.directory); }
  });
}

test("push fails closed when its configured confidential dictionary cannot be read", async () => {
  const state = fixture();
  const statePath = join(state.directory, "state.json");
  const store = new LocalPrStore({ path: statePath });
  await store.registerRepository({ repository: "LUDIARS/Product", rootPath: state.repoPath, baseRef: "main", testCases: [{ name: "unit" }] });
  try {
    await assert.rejects(() => guardMainPush({
      repoPath: state.repoPath, statePath,
      input: `${state.baseSha} ${state.baseSha} refs/heads/main ${"0".repeat(40)}\n`,
      authorizedPublication: true,
      env: { REVISOR_CONFIDENTIAL_TERMS_FILE: join(state.directory, "missing-terms.json") },
    }), /Cannot read the confidential terms file/);
  } finally { removeFixture(state.directory); }
});
