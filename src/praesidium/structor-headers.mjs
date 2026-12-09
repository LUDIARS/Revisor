import { lstatSync, realpathSync } from "node:fs";
import { isAbsolute, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";
import { resolveManagedServicePort } from "../catalog.mjs";
import { readConcordiaProjectOrigin } from "../concordia-context.mjs";
import { collectionError, collectionErrorCode } from "./collection-errors.mjs";
import { readHeaderManifest, requireHeaderDirectory, verifyHeaderTree } from "./structor-header-manifest.mjs";

const ludiarsOrigin = /^https:\/\/github\.com\/LUDIARS\/([a-z0-9_.-]+?)(?:\.git)?\/?$/i;
const checkoutOrigin = /^(?:https:\/\/github\.com\/|ssh:\/\/git@github\.com\/|git@github\.com:)LUDIARS\/([a-z0-9_.-]+?)(?:\.git)?\/?$/i;
const runtimeDirectory = fileURLToPath(new URL(".", import.meta.url));

function outsideReviewedRepository(root, path) {
  const rel = relative(root, path);
  if (rel === "" || (!isAbsolute(rel) && rel !== ".." && !rel.startsWith(`..${sep}`))) {
    throw collectionError("structor.inside-reviewed-repo");
  }
}

function headerLocation(root, env, name) {
  const headers = env.STRUCTOR_HEADERS_DIR
    || (env.LOCALAPPDATA && join(env.LOCALAPPDATA, "Structor", "headers"));
  if (!headers || !isAbsolute(headers)) throw collectionError("structor.location-unavailable");
  outsideReviewedRepository(root, resolve(headers));
  const directory = join(realpathSync.native(headers), name);
  outsideReviewedRepository(root, directory);
  requireHeaderDirectory(directory);
  return directory;
}

function hasMergeRepository(path) {
  try {
    return Boolean(lstatSync(path));
  } catch (error) {
    if (error?.code === "ENOENT") return false;
    throw error;
  }
}

// Concordia の場所は Excubitor の catalog (Excubitor が注入した CONCORDIA_PORT を含む) から引く。
function concordiaBaseUrl(env) {
  return `http://127.0.0.1:${resolveManagedServicePort(runtimeDirectory, env, "concordia")}`;
}

async function defaultRegistry(env) {
  const { createRevisorApiClient } = await import("../revisor-api-client.mjs");
  const { ApiRepositoryRegistry } = await import("../revisor-api-repositories.mjs");
  return new ApiRepositoryRegistry({ api: createRevisorApiClient({ env }) });
}

async function verifyRegisteredMain(manifest, root, env, registry) {
  const project = ludiarsOrigin.exec(manifest.origin)?.[1]?.toLowerCase();
  if (!project || project === "." || project === "..") throw collectionError("structor.repository-unregistered");
  let statePath, repository;
  try {
    const { resolveStateAnchorPath } = await import("../revisor-db.mjs");
    // Concordia が止まっている・答えが読めないときは registry-unavailable で止める (登録済みと見なさない)。
    const registeredOrigin = await readConcordiaProjectOrigin({
      baseUrl: concordiaBaseUrl(env), code: manifest.project,
    });
    if (ludiarsOrigin.exec(registeredOrigin)?.[1].toLowerCase() !== project) {
      throw collectionError("structor.repository-unregistered");
    }
    // 状態 DB の置き場は merge 用の複製の位置を決めるためだけに使う。 登録の照会は
    // DB を開かず Revisor サーバの API で行う (spec/feature/db-access-boundary.md)。
    statePath = resolve(resolveStateAnchorPath(env));
    outsideReviewedRepository(root, statePath);
    repository = await (registry ?? await defaultRegistry(env)).getRepository(`LUDIARS/${project}`);
  } catch (error) {
    if (collectionErrorCode(error)) throw error;
    throw collectionError("structor.registry-unavailable");
  }
  if (!repository) throw collectionError("structor.repository-unregistered");
  try {
    const { resolveMergeRepositoryPath } = await import("../merge-repository.mjs");
    const { runProcess } = await import("../process.mjs");
    const registeredRoot = realpathSync.native(repository.rootPath);
    outsideReviewedRepository(root, registeredRoot);
    const gitEnv = Object.fromEntries(Object.entries(env).filter(([name]) => !/^GIT_/i.test(name)));
    Object.assign(gitEnv, {
      GIT_NO_LAZY_FETCH: "1",
      GIT_ALLOW_PROTOCOL: "",
      GIT_OPTIONAL_LOCKS: "0",
      GIT_TERMINAL_PROMPT: "0",
    });
    const gitRead = (cwd, ...args) => runProcess({
      command: "git", cwd, args: ["--no-replace-objects", ...args], env: gitEnv, timeoutMs: 10_000,
    });
    const origin = await gitRead(registeredRoot, "config", "--local", "--no-includes", "--get", "remote.origin.url");
    if (!origin.ok || checkoutOrigin.exec(origin.stdout.trim())?.[1].toLowerCase() !== project) {
      throw collectionError("structor.repository-unregistered");
    }
    const mergePath = resolveMergeRepositoryPath({ repository, statePath });
    const mainRoot = hasMergeRepository(mergePath) ? realpathSync.native(mergePath) : registeredRoot;
    outsideReviewedRepository(root, mainRoot);
    const topLevel = await gitRead(mainRoot, "rev-parse", "--show-toplevel");
    const commit = await gitRead(mainRoot, "cat-file", "-t", manifest.commit);
    if (!topLevel.ok || relative(mainRoot, realpathSync.native(topLevel.stdout.trim())) !== "" || !commit.ok
        || commit.stdout.trim() !== "commit") {
      throw collectionError("structor.main-unavailable");
    }
    const ancestry = await gitRead(mainRoot, "merge-base", "--is-ancestor", manifest.commit, "refs/heads/main");
    if (!ancestry.ok) throw collectionError(ancestry.exitCode === 1
      ? "structor.commit-not-on-main" : "structor.main-unavailable");
  } catch (error) {
    if (collectionErrorCode(error)) throw error;
    throw collectionError("structor.main-unavailable");
  }
}

export async function verifyStructorHeaders(name, { root, env = process.env, now = Date.now, registry = null }) {
  const reviewedRoot = realpathSync.native(root);
  let directory;
  try {
    directory = headerLocation(reviewedRoot, env, name);
  } catch (error) {
    if (collectionErrorCode(error)) throw error;
    throw collectionError("structor.location-unavailable");
  }
  let manifest;
  try {
    manifest = readHeaderManifest(directory, name);
  } catch (error) {
    if (collectionErrorCode(error)) throw error;
    throw collectionError("structor.manifest-invalid");
  }
  await verifyRegisteredMain(manifest, reviewedRoot, env, registry);
  const include = join(directory, "include");
  try {
    verifyHeaderTree(include, manifest);
  } catch (error) {
    if (collectionErrorCode(error)) throw error;
    throw collectionError("structor.file-list-mismatch");
  }
  return { include, evidence: { name, commit: manifest.commit, verifiedAt: new Date(now()).toISOString() } };
}
