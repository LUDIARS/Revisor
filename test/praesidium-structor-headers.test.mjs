import test from "node:test";
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { execFileSync } from "node:child_process";
import { mkdirSync, mkdtempSync, realpathSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createServer } from "node:http";
import { LocalPrStore } from "../src/state-store.mjs";
import { resolveMergeRepositoryPath } from "../src/merge-repository.mjs";
import { resolveManagedGitRoot } from "../src/git-runtime.mjs";
import { nativePackageIncludes } from "../src/praesidium/native-host.mjs";
import { collectionErrorCode } from "../src/praesidium/collection-errors.mjs";
import { scanRepository } from "../src/praesidium/scan.mjs";
import { runSecurePlannedTests } from "../src/praesidium-ci.mjs";

const origin = "https://github.com/LUDIARS/Lorica.git";
const sha256 = input => createHash("sha256").update(input).digest("hex");
const git = (cwd, ...args) => execFileSync("git",
  ["-c", "user.name=fixture", "-c", "user.email=fixture@example.invalid", "-c", "core.hooksPath=", ...args],
  { cwd, encoding: "utf8", windowsHide: true }).trim();

// Concordia の登録の照会 (GET /v1/project-codes/:code/origin) だけを答える代わりのサーバ。
const registeredOrigins = new Map([
  ["Lo", "https://github.com/LUDIARS/Lorica/"],
  ["Un", "https://github.com/LUDIARS/Unregistered"],
]);

async function startConcordia(t) {
  const requests = [];
  const server = createServer((request, response) => {
    requests.push(`${request.method} ${request.url}`);
    const path = request.url ?? "";
    const code = /^\/v1\/project-codes\/([^/]+)\/origin$/.exec(path)?.[1];
    const decoded = code && decodeURIComponent(code);
    const found = request.method === "GET" && decoded && registeredOrigins.has(decoded);
    response.writeHead(found ? 200 : 404, { "content-type": "application/json" });
    response.end(JSON.stringify(found
      ? { code: decoded, repo_origin: registeredOrigins.get(decoded) }
      : { error: "project_code_not_found" }));
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  t.after(() => new Promise(resolve => server.close(resolve)));
  return { port: String(server.address().port), requests };
}

// Revisor サーバの登録の照会 (GET /v1/repositories) だけを答える代わりのサーバ。
// Praesidium は状態 DB を開かず、この API で登録を引く (spec/feature/db-access-boundary.md)。
async function startRevisor(t, statePath) {
  const requests = [];
  const server = createServer(async (request, response) => {
    requests.push(`${request.method} ${request.url}`);
    if (request.method !== "GET" || request.url !== "/v1/repositories") {
      response.writeHead(404, { "content-type": "application/json" });
      response.end(JSON.stringify({ error: "Not found." }));
      return;
    }
    const store = new LocalPrStore({ path: statePath });
    try {
      const repositories = await store.listRepositories();
      response.writeHead(200, { "content-type": "application/json" });
      response.end(JSON.stringify({ repositories }));
    } finally {
      await store.close();
    }
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  t.after(() => new Promise(resolve => server.close(resolve)));
  return { port: String(server.address().port), requests };
}

async function setup(t) {
  const temp = realpathSync.native(mkdtempSync(join(tmpdir(), "praesidium-structor-")));
  t.after(() => rmSync(temp, { recursive: true, force: true }));
  const root = join(temp, "reviewed");
  const checkout = join(temp, "registered");
  const localAppData = join(temp, "app-data");
  const headers = join(localAppData, "Structor", "headers");
  for (const dir of [root, checkout, headers]) mkdirSync(dir, { recursive: true });
  git(checkout, "init", "-q", "-b", "main");
  git(checkout, "remote", "add", "origin", origin);
  git(checkout, "commit", "-qm", "approved", "--allow-empty");
  const commit = git(checkout, "rev-parse", "HEAD");
  git(checkout, "checkout", "-qb", "pending");
  git(checkout, "commit", "-qm", "pending", "--allow-empty");
  const pending = git(checkout, "rev-parse", "HEAD");
  const statePath = join(temp, "revisor.db");
  const concordia = await startConcordia(t);
  const registration = { repository: "LUDIARS/Lorica", rootPath: checkout, baseRef: "main" };
  const registry = new LocalPrStore({ path: statePath });
  try { await registry.registerRepository(registration); }
  finally { await registry.close(); }
  const revisor = await startRevisor(t, statePath);
  const gitRuntime = resolveManagedGitRoot();
  return { concordia, revisor, root, checkout, headers, commit, pending, registration, statePath, now: () => 123,
    env: { ...process.env, LOCALAPPDATA: localAppData, REVISOR_CONFIG_PATH: join(temp, "revisor.config.json"),
      REVISOR_DB_PATH: statePath, CONCORDIA_PORT: concordia.port, REVISOR_PORT: revisor.port, REVISOR_GIT_TRUST_CONFIG: join(temp, "git-trust.gitconfig"),
      STRUCTOR_HEADERS_DIR: headers, ...(gitRuntime && { REVISOR_GIT_ROOT: gitRuntime.root }) } };
}

function packageFixture({ headers, commit, project = "Lo" }, mutate = () => {}) {
  const name = `${project.toLowerCase()}-${commit.slice(0, 12)}`;
  const directory = join(headers, name);
  const include = join(directory, "include");
  mkdirSync(join(include, "nested"), { recursive: true });
  const a = "int a(void);\n", b = "int b(void);\n";
  writeFileSync(join(include, "a.h"), a);
  writeFileSync(join(include, "nested", "b.h"), b);
  const first = { path: "a.h", size: a.length, sha256: sha256(a) };
  const second = { path: "nested/b.h", size: b.length, sha256: sha256(b) };
  const manifest = { schemaVersion: 1, name, commit, project, origin, includeSubdir: "include",
    ancestorOf: "main", ancestorCheckedAt: "2026-11-30T06:00:00.000Z", files: [first, second],
    treeSha256: sha256(`a.h\t${first.sha256}\t${a.length}\nnested/b.h\t${second.sha256}\t${b.length}\n`) };
  mutate(manifest);
  writeFileSync(join(directory, "manifest.json"), JSON.stringify(manifest));
  return { name, include };
}

const resolvePackage = (fixture, name) => nativePackageIncludes([name], {}, fixture);
const expectError = (fixture, name, code) => assert.rejects(resolvePackage(fixture, name),
  error => collectionErrorCode(error) === `structor.${code}`);

test("native header resolution prefers host configuration and keeps the missing-package error for ordinary names", async () => {
  const name = "lorica-0123456789ab";
  const path = join(tmpdir(), "installed-headers");
  const host = { includePackages: { [name]: path } };
  assert.deepEqual(await nativePackageIncludes([name], host), { includes: [path], verified: [] });
  await assert.rejects(nativePackageIncludes(["external"], host), /header package not installed on inspection host/);
});

test("verified Structor headers are passed to clang and recorded in the review preflight", async (t) => {
  const fixture = await setup(t);
  delete fixture.env.STRUCTOR_HEADERS_DIR;
  const { name, include } = packageFixture(fixture);
  git(fixture.root, "init", "-q", "-b", "main");
  const units = ["first.cpp", "second.cpp"].map(file => ({ file, standard: "c++20", packages: [name] }));
  const source = "int entry() { return 0; }\n";
  for (const { file } of units) writeFileSync(join(fixture.root, file), source);
  writeFileSync(join(fixture.root, "praesidium.json"), JSON.stringify({ version: 1, native: units }));
  let passes = 0;
  const [result] = await runSecurePlannedTests({ worktreePath: fixture.root, env: fixture.env }, {
    scan: options => scanRepository({ ...options, now: fixture.now, collect: () => units.map(({ file }) => ({ file, source })),
      nativeExecute: async (_command, args) => {
        assert.equal(args[args.indexOf("-isystem") + 1], include);
        passes++;
        return { ok: true };
      } }),
    runTests: async () => [],
  });
  assert.equal(result.status, "passed", JSON.stringify(result.security));
  assert.equal(passes, 6);
  assert.deepEqual(result.security.coverage.nativeVerifiedPackages,
    [{ name, commit: fixture.commit, verifiedAt: "1970-01-01T00:00:00.123Z" }]);

  git(fixture.checkout, "branch", "-f", "main", fixture.pending);
  const tampered = packageFixture({ ...fixture, commit: fixture.pending });
  writeFileSync(join(tampered.include, "a.h"), "int x(void);\n");
  units[1].packages.push(tampered.name);
  writeFileSync(join(fixture.root, "praesidium.json"), JSON.stringify({ version: 1, native: units }));
  const [blocked] = await runSecurePlannedTests({ worktreePath: fixture.root, env: fixture.env }, {
    scan: options => scanRepository({ ...options, now: fixture.now, collect: () => units.map(({ file }) => ({ file, source })),
      nativeExecute: async () => assert.fail("unverified package reached compiler") }),
    runTests: async () => assert.fail("incomplete inspection reached tests"),
  });
  assert.equal(blocked.status, "error");
  assert.equal(JSON.parse(blocked.output.text).reasonCode, "structor.file-mismatch");
  assert.deepEqual(blocked.security.coverage.nativeVerifiedPackages, result.security.coverage.nativeVerifiedPackages);
});

test("Structor ancestry is verified in Git and prefers Revisor's isolated main", async (t) => {
  const fixture = await setup(t);
  const { name } = packageFixture({ ...fixture, commit: fixture.pending });
  await expectError(fixture, name, "commit-not-on-main");
  const isolated = resolveMergeRepositoryPath({ repository: fixture.registration, statePath: fixture.statePath });
  mkdirSync(isolated, { recursive: true });
  git(isolated, "init", "-q", "-b", "main");
  git(isolated, "fetch", "-q", fixture.checkout, "refs/heads/main");
  git(isolated, "update-ref", "refs/heads/main", fixture.commit);
  git(isolated, "fetch", "-q", fixture.checkout, "refs/heads/pending");
  git(fixture.checkout, "branch", "-f", "main", fixture.pending);
  await expectError(fixture, name, "commit-not-on-main");
  git(isolated, "update-ref", "refs/heads/main", fixture.pending);
  assert.equal((await resolvePackage(fixture, name)).verified[0].commit, fixture.pending);
});

for (const [label, mutate, code, project] of [
  ["unregistered LUDIARS repository", manifest => {
    manifest.origin = "https://github.com/LUDIARS/Unregistered.git";
  }, "repository-unregistered", "Un"],
  ["unregistered project code", () => {}, "repository-unregistered", "Missing"],
  ["external origin", manifest => { manifest.origin = "https://github.com/other/Lorica.git"; }, "repository-unregistered"],
  ["project and origin mismatch", manifest => { manifest.origin = "https://github.com/LUDIARS/Ergo"; }, "repository-unregistered"],
  ["bad package name", manifest => { manifest.name = `other-${manifest.commit.slice(0, 12)}`; }, "name-commit-mismatch"],
  ["bad commit prefix", manifest => { manifest.commit = "0".repeat(40); }, "name-commit-mismatch"],
  ["bad tree digest", manifest => { manifest.treeSha256 = "0".repeat(64); }, "tree-hash-mismatch"],
  ["wrong schema version", manifest => { manifest.schemaVersion = 2; }, "manifest-invalid"],
  ["traversal in inventory", manifest => { manifest.files[0].path = "../b.h"; }, "manifest-invalid"],
  ["unsorted inventory", manifest => { manifest.files.reverse(); }, "manifest-invalid"],
  ["oversized inventory", manifest => { manifest.files[0].size = 33 * 1024 * 1024; }, "limit"],
]) {
  test(`Structor rejects ${label}`, async (t) => {
    const fixture = await setup(t);
    const { name } = packageFixture({ ...fixture, project }, mutate);
    await expectError(fixture, name, code);
  });
}

for (const [label, mutate, code] of [
  ["an added file", include => writeFileSync(join(include, "extra.h"), ""), "file-list-mismatch"],
  ["an omitted file", include => rmSync(join(include, "a.h")), "file-list-mismatch"],
  ["a link", include => symlinkSync(join(include, "nested"), join(include, "link"), "junction"), "unsafe-entry"],
]) {
  test(`Structor rejects ${label}`, async (t) => {
    const fixture = await setup(t);
    const { name, include } = packageFixture(fixture);
    mutate(include);
    await expectError(fixture, name, code);
  });
}

test("Structor rejects a header store inside the reviewed repository, including through a link", async (t) => {
  const fixture = await setup(t);
  const headers = join(fixture.root, "headers");
  const { name } = packageFixture({ ...fixture, headers });
  fixture.env.STRUCTOR_HEADERS_DIR = headers;
  await expectError(fixture, name, "inside-reviewed-repo");
  const alias = join(fixture.headers, "alias");
  symlinkSync(headers, alias, "junction");
  fixture.env.STRUCTOR_HEADERS_DIR = alias;
  await expectError(fixture, name, "inside-reviewed-repo");
});

test("Structor asks Concordia's HTTP API for the registered origin instead of opening its database", async (t) => {
  const fixture = await setup(t);
  const { name } = packageFixture(fixture);
  assert.equal((await resolvePackage(fixture, name)).verified[0].commit, fixture.commit);
  assert.deepEqual(fixture.concordia.requests, ["GET /v1/project-codes/Lo/origin"]);
});

test("Structor asks Revisor's HTTP API for the registered checkout instead of opening the state DB", async (t) => {
  const fixture = await setup(t);
  const { name } = packageFixture(fixture);
  assert.equal((await resolvePackage(fixture, name)).verified[0].commit, fixture.commit);
  assert.deepEqual(fixture.revisor.requests, ["GET /v1/repositories"]);
});

test("Structor fails closed as registry-unavailable while the Revisor server is stopped", async (t) => {
  const fixture = await setup(t);
  const { name } = packageFixture(fixture);
  const stopped = createServer();
  await new Promise(resolve => stopped.listen(0, "127.0.0.1", resolve));
  const port = String(stopped.address().port);
  await new Promise(resolve => stopped.close(resolve));
  fixture.env.REVISOR_PORT = port;
  await expectError(fixture, name, "registry-unavailable");
});

test("Structor fails closed as registry-unavailable while Concordia is stopped", async (t) => {
  const fixture = await setup(t);
  const { name } = packageFixture(fixture);
  const stopped = createServer();
  await new Promise(resolve => stopped.listen(0, "127.0.0.1", resolve));
  const port = String(stopped.address().port);
  await new Promise(resolve => stopped.close(resolve));
  fixture.env.CONCORDIA_PORT = port;
  await expectError(fixture, name, "registry-unavailable");
});
