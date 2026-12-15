import { createHash } from "node:crypto";
import { access, lstat, mkdir, mkdtemp, rename, rm } from "node:fs/promises";
import { dirname, isAbsolute, join, resolve } from "node:path";
import { withFileLock } from "./file-lock.mjs";
import { runProcess } from "./process.mjs";
import { assertSafeRef, git } from "./workspace.mjs";
import { contract } from './contract-runtime.mjs'; /* augur-inject:import:fc2a4ae0 */
import augurContract_7759205e from '../contracts/catch-up-merge-base-from-source.contract.mjs'; /* augur-inject:contract-predicate:a927f86d */
import augurContract_5714cc19 from '../contracts/recover-merge-index-lock.contract.mjs'; /* augur-inject:contract-predicate:35a38af2 */

const MERGE_REPOSITORIES_DIRECTORY = "merge-repositories";
/** merge repository の親ディレクトリを状態 DB の隣から移す環境変数 (設定 mergeRepositoriesRoot を CLI が写す)。 */
export const MERGE_REPOSITORIES_ROOT_ENV = "REVISOR_MERGE_REPOSITORIES_ROOT";
const SOURCE_REMOTE = "revisor-source";
const STRUCTOR_LOCK_ENV = new Set(["localappdata", "path", "systemroot", "temp", "tmp", "windir"]);

function portableAbsolutePath(path) {
  return resolve(path).replaceAll("\\", "/");
}

async function indexLockExists(path) {
  try {
    await lstat(path);
    return true;
  } catch (error) {
    if (error.code === "ENOENT") return false;
    throw error;
  }
}

/** Recover a stale index lock on the normal, reviewed automatic merge path. */
export async function recoverMergeIndexLock(repository, {
  env = process.env,
  platform = process.platform,
  execute = runProcess,
} = {}) {
  if (platform !== "win32" || !repository.registeredRootPath) return false;
  const cwd = resolve(repository.rootPath);
  if (cwd.toLowerCase() === resolve(repository.registeredRootPath).toLowerCase()) return false;
  // The persistent merge repository is an independent clone with its own .git.
  const indexLock = join(cwd, ".git", "index.lock");
  if (!await indexLockExists(indexLock)) return false;
  if (!env.LOCALAPPDATA || !isAbsolute(env.LOCALAPPDATA)) {
    throw new Error("Structor lock clear requires an absolute LOCALAPPDATA path.");
  }
  const result = await execute({
    command: join(env.LOCALAPPDATA, "Structor", "bin", "structor.exe"),
    args: ["--json", "lock", "clear", cwd],
    cwd,
    env: Object.fromEntries(Object.entries(env).filter(([key]) => STRUCTOR_LOCK_ENV.has(key.toLowerCase()))),
    timeoutMs: 120_000,
  });
  let response;
  try {
    response = JSON.parse(result.stdout);
  } catch {
    throw new Error(`Structor lock clear did not return JSON: ${result.stderr?.trim() || "missing or invalid response"}`);
  }
  if (!result.ok || response?.ok !== true || response.operation !== "lock clear"
      || !Array.isArray(response.result?.removed)) {
    const reason = response?.error?.code
      ? `${response.error.code}: ${response.error.message ?? ""}`.trim()
      : "unexpected lock clear response";
    throw new Error(`Structor lock clear failed: ${reason}`);
  }
  if (await indexLockExists(indexLock)) {
    throw new Error("Structor lock clear returned successfully, but index.lock is still present.");
  }
  return true;
}
// @ts-expect-error augur-inject
recoverMergeIndexLock = contract(recoverMergeIndexLock, { ...augurContract_5714cc19, contractId: 'C-34', mode: 'observe', sample: 1, where: 'src/merge-repository.mjs:28', rule: 'contract-wrap', id: '5714cc19' }); /* augur-inject:contract-wrap:5714cc19 */

async function registeredSourceDirectories(rootPath, runGit) {
  const sourcePath = portableAbsolutePath(rootPath);
  // Resolving the git directory already opens the contaminated repository, so it
  // needs the same trust the clone does. Only the registered root is known
  // before Git answers, and a worktree-scoped entry does not cover the gitdir a
  // linked worktree points at, so carry the conventional `<root>/.git` as well:
  // both are derived from the registered path, never guessed from Git output.
  const discoveryDirectories = [sourcePath, `${sourcePath}/.git`];
  const gitDirectory = portableAbsolutePath(
    await runGit(rootPath, sourceGitArgs(discoveryDirectories, [
      "rev-parse",
      "--absolute-git-dir",
    ])),
  );
  return [...new Set([sourcePath, gitDirectory])];
}

function sourceGitArgs(sourceDirectories, args) {
  return [
    ...sourceDirectories.flatMap((path) => ["-c", `safe.directory=${path}`]),
    ...args,
  ];
}

function repositoryDirectoryName(repository) {
  const slug = repository.repository
    .toLowerCase()
    .replace(/[^a-z0-9._-]+/g, "-")
    .replace(/^-+|-+$/g, "")
    || "repository";
  const digest = createHash("sha256")
    .update(repository.repository.toLowerCase())
    .digest("hex")
    .slice(0, 12);
  return `${slug}-${digest}`;
}

/**
 * merge repository を置く親ディレクトリ。既定は状態 DB と同じ data directory の
 * merge-repositories/。 REVISOR_MERGE_REPOSITORIES_ROOT があればそこを使う。
 * 登録 checkout と同じドライブに置くと、初期化の local clone が object をハードリンクで
 * 済ませられる (別ドライブだと全 object を複製し、大きなリポは時間切れになる)。
 *
 * @implements SPEC-MERGE-REPOSITORIES-ROOT
 */
export function resolveMergeRepositoriesRoot(statePath, env = process.env) {
  if (typeof statePath !== "string" || !statePath.trim()) {
    throw new TypeError("The Revisor state path is required for merge preparation.");
  }
  const configured = typeof env[MERGE_REPOSITORIES_ROOT_ENV] === "string"
    ? env[MERGE_REPOSITORIES_ROOT_ENV].trim()
    : "";
  if (!configured) return join(dirname(resolve(statePath)), MERGE_REPOSITORIES_DIRECTORY);
  if (!isAbsolute(configured)) {
    throw new TypeError(`${MERGE_REPOSITORIES_ROOT_ENV} must be an absolute path.`);
  }
  return resolve(configured);
}

/**
 * 設定 mergeRepositoriesRoot を環境変数へ写す。 CLI の起動時に 1 度呼ぶ。 環境変数が既に
 * あればそちらを優先する (Excubitor の catalog などで明示されたもの)。 子のワーカーは環境を
 * 継ぐので、サーバ・ワーカー・CLI のどこで解決しても同じ場所になる。
 *
 * @implements SPEC-MERGE-REPOSITORIES-ROOT
 */
export function applyMergeRepositoriesRootSetting(env, settings) {
  const configured = typeof settings?.mergeRepositoriesRoot === "string"
    ? settings.mergeRepositoriesRoot.trim()
    : "";
  const explicit = typeof env[MERGE_REPOSITORIES_ROOT_ENV] === "string"
    && env[MERGE_REPOSITORIES_ROOT_ENV].trim();
  if (!configured || explicit) return;
  env[MERGE_REPOSITORIES_ROOT_ENV] = configured;
}

export function resolveMergeRepositoryPath({ repository, statePath, env = process.env }) {
  return join(resolveMergeRepositoriesRoot(statePath, env), repositoryDirectoryName(repository));
}

async function pathExists(path) {
  try {
    await access(path);
    return true;
  } catch {
    return false;
  }
}

async function initializeMergeRepository({
  repositoriesRoot,
  mergeRoot,
  repository,
  baseRef,
  sourceDirectories,
  runGit,
}) {
  const stagingRoot = await mkdtemp(join(repositoriesRoot, ".initialize-"));
  const stagedRepository = join(stagingRoot, "repository");
  try {
    // A local clone hard-links immutable object files when possible, but keeps
    // its refs, index, worktree, and future objects independent. Do not use
    // --shared: its alternates file would make this repository depend on the
    // registered checkout. Keeping the local clone fast matters because this
    // path runs before every merge.
    await runGit(repositoriesRoot, sourceGitArgs(sourceDirectories, [
      "clone",
      "--no-checkout",
      "--origin",
      SOURCE_REMOTE,
      "--",
      repository.rootPath,
      stagedRepository,
    ]), 300_000);
    let baseSha;
    try {
      baseSha = await runGit(stagedRepository, [
        "rev-parse",
        "--verify",
        `refs/heads/${baseRef}`,
      ]);
    } catch {
      await runGit(stagedRepository, sourceGitArgs(sourceDirectories, [
        "fetch",
        "--no-tags",
        SOURCE_REMOTE,
        `+refs/heads/${baseRef}:refs/heads/${baseRef}`,
      ]));
      baseSha = await runGit(stagedRepository, [
        "rev-parse",
        "--verify",
        `refs/heads/${baseRef}`,
      ]);
    }
    // Keep no branch checked out. Branch movement can then use update-ref CAS,
    // while the persistent worktree retains Revisor's local version file.
    await runGit(stagedRepository, ["checkout", "--detach", baseSha]);
    await runGit(stagedRepository, [
      "config",
      "revisor.repository",
      repository.repository,
    ]);
    await rename(stagedRepository, mergeRoot);
  } finally {
    await rm(stagingRoot, {
      recursive: true,
      force: true,
      maxRetries: 10,
      retryDelay: 200,
    });
  }
}

async function assertMergeRepositoryIdentity(mergeRoot, repository, runGit) {
  const inside = await runGit(mergeRoot, ["rev-parse", "--is-inside-work-tree"]);
  if (inside !== "true") {
    throw new Error(`Revisor merge repository is invalid: ${mergeRoot}`);
  }
  const identity = await runGit(mergeRoot, ["config", "--get", "revisor.repository"]);
  if (identity.toLowerCase() !== repository.repository.toLowerCase()) {
    throw new Error(
      `Revisor merge repository identity mismatch at '${mergeRoot}'.`,
    );
  }
}

async function isAncestorOrFalse(runGit, rootPath, ancestor, descendant) {
  try {
    await runGit(rootPath, ["merge-base", "--is-ancestor", ancestor, descendant]);
    return true;
  } catch {
    // Any failure, not only "not an ancestor", must keep the base where it is.
    return false;
  }
}

/**
 * Fast-forward the merge repository's base to the registered checkout's base.
 *
 * The registered checkout is the local source of truth for the base branch.
 * When it has moved ahead (for example `git merge --ff-only origin/main` after
 * GitHub advanced), merges must start from it; otherwise a prepared merge built
 * on the old base is classified as current and publication keeps comparing
 * GitHub against a base it no longer descends from. The base only moves when
 * the source base contains the current one, and moves with a compare-and-swap.
 *
 * @returns {Promise<{status: "advanced"|"already"|"source_behind"|"diverged", mergeBaseSha: string, sourceBaseSha: string}>}
 */
export async function catchUpMergeBaseFromSource({
  mergeRoot,
  sourceRoot,
  baseRef,
  sourceDirectories,
  runGit = git,
}) {
  assertSafeRef(baseRef, "base_ref");
  const ref = `refs/heads/${baseRef}`;
  const stagingRef = `refs/revisor/source-base/${baseRef}`;
  try {
    await runGit(mergeRoot, sourceGitArgs(sourceDirectories, [
      "fetch",
      "--no-tags",
      "--force",
      portableAbsolutePath(sourceRoot),
      `+${ref}:${stagingRef}`,
    ]), 300_000);
    const sourceBaseSha = await runGit(mergeRoot, ["rev-parse", "--verify", stagingRef]);
    const mergeBaseSha = await runGit(mergeRoot, ["rev-parse", "--verify", ref]);
    if (mergeBaseSha.toLowerCase() === sourceBaseSha.toLowerCase()) {
      return { status: "already", mergeBaseSha, sourceBaseSha };
    }
    if (await isAncestorOrFalse(runGit, mergeRoot, mergeBaseSha, sourceBaseSha)) {
      await runGit(mergeRoot, ["update-ref", ref, sourceBaseSha, mergeBaseSha]);
      return { status: "advanced", mergeBaseSha: sourceBaseSha, sourceBaseSha };
    }
    const status = await isAncestorOrFalse(runGit, mergeRoot, sourceBaseSha, mergeBaseSha)
      ? "source_behind"
      : "diverged";
    return { status, mergeBaseSha, sourceBaseSha };
  } finally {
    await runGit(mergeRoot, ["update-ref", "-d", stagingRef]).catch(() => undefined);
  }
}
// @ts-expect-error augur-inject
catchUpMergeBaseFromSource = contract(catchUpMergeBaseFromSource, { ...augurContract_7759205e, contractId: 'C-18', mode: 'observe', sample: 1, where: 'src/merge-repository.mjs:170', rule: 'contract-wrap', id: '7759205e' }); /* augur-inject:contract-wrap:7759205e */

/**
 * Prepare Revisor's persistent, independent merge repository for one local PR.
 * Only Git metadata and objects are read from the registered source checkout,
 * and the clone's base is fast-forwarded when the source base has moved ahead;
 * its worktree, refs, index, branch, stash, hooks, and ignored files are never changed.
 */
export async function prepareMergeRepository({
  repository,
  pullRequest,
  statePath,
  runGit = git,
}) {
  if (!repository?.repository || !repository?.rootPath) {
    throw new TypeError("A registered repository is required for merge preparation.");
  }
  if (!pullRequest?.headRef || !pullRequest?.baseRef) {
    throw new TypeError("A local PR with head and base refs is required for merge preparation.");
  }
  assertSafeRef(pullRequest.headRef, "head_ref");
  assertSafeRef(pullRequest.baseRef, "base_ref");

  const repositoriesRoot = resolveMergeRepositoriesRoot(statePath);
  const mergeRoot = resolveMergeRepositoryPath({ repository, statePath });
  await mkdir(repositoriesRoot, { recursive: true });
  // Review admission now prepares this repository too, so two independent
  // submissions can reach first-time initialization or fetch concurrently.
  // Serialize the whole prepare transaction across processes: existence checks
  // alone cannot prevent two staging clones from racing to the same rename.
  const preparationLockPath = join(
    repositoriesRoot,
    `${repositoryDirectoryName(repository)}.prepare`,
  );
  return withFileLock(preparationLockPath, async () => {
    const sourceDirectories = await registeredSourceDirectories(repository.rootPath, runGit);
    if (!await pathExists(mergeRoot)) {
      await initializeMergeRepository({
        repositoriesRoot,
        mergeRoot,
        repository,
        baseRef: pullRequest.baseRef,
        sourceDirectories,
        runGit,
      });
    }

    await assertMergeRepositoryIdentity(mergeRoot, repository, runGit);
    // A registration may be updated to a moved checkout. The isolated repository
    // follows that explicit registration; source-side operations are limited to
    // resolving its git directory and local clone/fetch reads.
    await runGit(mergeRoot, [
      "remote",
      "set-url",
      SOURCE_REMOTE,
      resolve(repository.rootPath),
    ]);
    await runGit(mergeRoot, sourceGitArgs(sourceDirectories, [
      "fetch",
      "--no-tags",
      "--force",
      SOURCE_REMOTE,
      `+refs/heads/${pullRequest.headRef}:refs/heads/${pullRequest.headRef}`,
    ]), 300_000);
    // The merge base is owned by Revisor, but it must not fall behind the
    // registered checkout. A human fast-forwarding the checkout to GitHub was
    // otherwise invisible here: the clone kept the old base, a prepared merge on
    // that base still looked current, and publication failed forever (Praeforma
    // #3386). Only a fast-forward is taken; a clone ahead of the checkout is the
    // normal pre-publication state, and a divergence is left for diagnosis.
    await catchUpMergeBaseFromSource({
      mergeRoot,
      sourceRoot: repository.rootPath,
      baseRef: pullRequest.baseRef,
      sourceDirectories,
      runGit,
    });
    return {
      ...repository,
      registeredRootPath: repository.rootPath,
      rootPath: mergeRoot,
    };
  }, { label: "merge-repository-prepare", timeoutMs: 300_000 });
}

/**
 * Revisor 所有の merge repository が持つ base と、 登録元 checkout の base の関係を読む。
 *
 * merge base は Revisor の所有物で、 登録元からは fast-forward で追従するときしか動かない
 * (`catchUpMergeBaseFromSource`)。 両者が別系列になると追従もできず、 載せ替えは
 * 「誰も持っていない base」の上で走り続け、 提出元をいくら rebase しても直らない衝突を
 * 出し続ける。 起きていることを名指しできるように、 関係だけを読んで返す。
 *
 * 返り値の `diverged` は「どちらももう一方の祖先ではない」状態だけを指す。 merge base が
 * 登録元より進んでいるのは publication 前の正常な状態なので diverged には数えない。
 */
export async function readBaseDivergence({ repository, baseRef }) {
  const registeredRootPath = repository?.registeredRootPath;
  if (!registeredRootPath || !repository?.rootPath) return null;
  try {
    assertSafeRef(baseRef, "base_ref");
    const ref = `refs/heads/${baseRef}`;
    const mergeBaseSha = await git(repository.rootPath, ["rev-parse", "--verify", ref]);
    const registeredBaseSha = await git(registeredRootPath, ["rev-parse", "--verify", ref]);
    if (mergeBaseSha === registeredBaseSha) {
      return { diverged: false, mergeBaseSha, registeredBaseSha };
    }
    const ancestor = async (candidate, descendant) => {
      try {
        await git(repository.rootPath, [
          "merge-base",
          "--is-ancestor",
          candidate,
          descendant,
        ]);
        return true;
      } catch {
        return false;
      }
    };
    const diverged = !await ancestor(registeredBaseSha, mergeBaseSha)
      && !await ancestor(mergeBaseSha, registeredBaseSha);
    return { diverged, mergeBaseSha, registeredBaseSha };
  } catch {
    // 診断のための読み取りなので、 読めないことでマージ経路を失敗させない。
    return null;
  }
}

/**
 * `.revisor-version` の初期化コミットを、 merge repository の base にも同じ SHA で載せる。
 *
 * 初期化 (`initializeLocalVersion`) は登録 checkout の base branch へ直接コミットする。
 * 当時の merge repository の base は登録元から refresh しなかったので、 初期化コミットが
 * merge repository に永遠に届かず、 次のマージで 2 つの base が別系列になった
 * (2026-09-21 の点検で 84 件中 25 件がこれで分岐していた)。 現在は merge 準備の
 * fast-forward 追従 (`catchUpMergeBaseFromSource`) でも届くが、 初期化直後に揃える
 * この経路はそのまま残す。
 *
 * そこで初期化コミットを積んだ直後に限り、 merge repository の base が**その親と同じ**
 * (= 初期化直前まで揃っていた) ときだけ、 同じコミットへ fast-forward する。 CAS で
 * 旧値を確かめてから動かすので、 並行して動いた base を上書きしない。 揃っていなかった
 * base は触らず、 呼び出し側が報告できるよう状態だけ返す。
 *
 * @returns {Promise<{status: "advanced"|"already"|"no-merge-repository"|"not-in-step", mergeBaseSha?: string}>}
 */
export async function advanceMergeBaseAfterBootstrap({
  repository,
  statePath,
  baseRef,
  parentSha,
  bootstrapSha,
  runGit = git,
}) {
  if (!repository?.repository || !repository?.rootPath) {
    throw new TypeError("A registered repository is required to advance the merge base.");
  }
  assertSafeRef(baseRef, "base_ref");
  const mergeRoot = resolveMergeRepositoryPath({ repository, statePath });
  // まだ一度もマージしていないリポには merge repository が無い。 後で初期化されるときに
  // 登録 checkout から複製されるので、 初期化コミットも自然に含まれる。
  if (!await pathExists(mergeRoot)) return { status: "no-merge-repository" };

  const repositoriesRoot = resolveMergeRepositoriesRoot(statePath);
  // prepareMergeRepository と同じロックで直列化する。 準備中の fetch と base の移動が
  // 交差しないように。
  const preparationLockPath = join(
    repositoriesRoot,
    `${repositoryDirectoryName(repository)}.prepare`,
  );
  return withFileLock(preparationLockPath, async () => {
    const ref = `refs/heads/${baseRef}`;
    const mergeBaseSha = await runGit(mergeRoot, ["rev-parse", "--verify", ref]);
    if (mergeBaseSha === bootstrapSha) return { status: "already", mergeBaseSha };
    if (mergeBaseSha !== parentSha) return { status: "not-in-step", mergeBaseSha };

    const sourceDirectories = await registeredSourceDirectories(repository.rootPath, runGit);
    const stagingRef = `refs/revisor-bootstrap/${baseRef}`;
    try {
      await runGit(mergeRoot, sourceGitArgs(sourceDirectories, [
        "fetch",
        "--no-tags",
        "--force",
        portableAbsolutePath(repository.rootPath),
        `+${ref}:${stagingRef}`,
      ]), 300_000);
      const fetched = await runGit(mergeRoot, ["rev-parse", "--verify", stagingRef]);
      if (fetched !== bootstrapSha) {
        // 初期化の直後に登録元がさらに動いた。 初期化コミットだけを載せる前提が崩れて
        // いるので、 base は動かさない。
        return { status: "not-in-step", mergeBaseSha };
      }
      await runGit(mergeRoot, ["update-ref", ref, bootstrapSha, parentSha]);
      return { status: "advanced", mergeBaseSha: bootstrapSha };
    } finally {
      await runGit(mergeRoot, ["update-ref", "-d", stagingRef]).catch(() => undefined);
    }
  }, { label: "merge-repository-bootstrap", timeoutMs: 300_000 });
}
