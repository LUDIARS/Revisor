import {
  access,
  chmod,
  mkdir,
  readdir,
  readFile,
  stat,
  unlink,
  writeFile,
} from "node:fs/promises";
import { constants } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, resolve, sep } from "node:path";
import { resolveRepositoryWorkflow, WORKFLOW_GITHUB } from "./repository-workflow.mjs";
import { BRANCH_PUSH_ENV_FLAG } from "./branch-push-flag.mjs";
import { scanOutgoingHistory } from "./outgoing-history.mjs";
import { resolveDestinationRemotes } from "./push-destination.mjs";
import { createRevisorApiClient } from "./revisor-api-client.mjs";
import { ApiRepositoryRegistry } from "./revisor-api-repositories.mjs";
import { git } from "./workspace.mjs";
import { runProcess } from "./process.mjs";
import { contract } from './contract-runtime.mjs'; /* augur-inject:import:3bd5e66c */
import augurContract_02932a3a from '../contracts/install-push-guard.contract.mjs'; /* augur-inject:contract-predicate:b32df1b1 */

const MANAGED_MARKER = "# LUDIARS Revisor managed pre-push hook";
const ZERO_SHA = /^0+$/;

function shellQuote(value) {
  return `'${String(value).replace(/'/g, `'\"'\"'`)}'`;
}

function gitEnvironment() {
  return Object.fromEntries(Object.entries(process.env).filter(([key]) =>
    key !== "GIT_CONFIG_COUNT" && !/^GIT_CONFIG_(?:KEY|VALUE)_\d+$/.test(key)));
}

async function unconfiguredGit(repoPath, args) {
  const result = await runProcess({ command: "git", args, cwd: repoPath, env: gitEnvironment() });
  if (!result.ok) {
    // Callers tell "git config --get: key not set" (exit 1) from a real failure by this code.
    throw Object.assign(
      new Error(`git ${args[0]} failed: ${result.stderr.trim() || result.stdout.trim()}`),
      { exitCode: result.exitCode },
    );
  }
  return result.stdout.trim();
}

// A hooks directory injected from outside (a session's core.hooksPath under TEMP)
// must not be captured as the original hook. The repository's own git directory is
// never injected, even when the repository itself lives under TEMP.
function unsafeOriginalHookDirectory(directory, commonDirectory) {
  const normalized = resolve(directory).toLowerCase();
  const own = resolve(commonDirectory).toLowerCase();
  if (normalized === own || normalized.startsWith(`${own}${sep}`)) return false;
  return normalized.startsWith(resolve(tmpdir()).toLowerCase()) || normalized.includes("concordia-session-hooks");
}

async function existingFile(path) {
  try { return (await stat(path)).isFile(); } catch (error) { if (error?.code === "ENOENT") return false; throw error; }
}

export async function pushGuardNeedsInstall(options) {
  const commonDirectory = resolve(options.repoPath, await git(options.repoPath, ["rev-parse", "--git-common-dir"]));
  const hookPath = resolve(commonDirectory, "revisor-hooks", "pre-push");
  try {
    const content = await readFile(hookPath, "utf8");
    return !content.includes(MANAGED_MARKER)
      || !content.includes(shellQuote(options.cliPath))
      || !content.includes(shellQuote(options.statePath))
      || !content.includes(shellQuote(options.repoPath))
      || !content.includes(shellQuote(options.nodePath ?? process.execPath));
  } catch (error) { if (error?.code === "ENOENT") return true; throw error; }
}

export async function installPushGuard({
  repoPath,
  cliPath,
  statePath,
  nodePath = process.execPath,
}) {
  const configuredPath = await unconfiguredGit(repoPath, ["rev-parse", "--git-path", "hooks/pre-push"]);
  const existingHookPath = resolve(repoPath, configuredPath);
  let existing = "";
  try {
    existing = await readFile(existingHookPath, "utf8");
  } catch (error) {
    if (error?.code !== "ENOENT") throw error;
  }
  // 既に managed hook が入っている再導入でも、記録済みの「元 hook」メタデータは使わない。
  // 元 hook は毎回グローバル core.hooksPath から解決し直す (以前の導入で一時ディレクトリを
  // 捕獲していても、この再導入で正常形に戻る)。プロキシの同期と stale 削除も同じ経路で行う。
  const managedExisting = existing.includes(MANAGED_MARKER);
  const commonDirectory = resolve(repoPath, await git(repoPath, ["rev-parse", "--git-common-dir"]));
  const managedDirectory = resolve(commonDirectory, "revisor-hooks");
  const hookPath = resolve(managedDirectory, "pre-push");
  await mkdir(managedDirectory, { recursive: true });
  let sourceDirectory = dirname(existingHookPath);
  if (existing && !managedExisting && sourceDirectory.toLowerCase() === managedDirectory.toLowerCase()) {
    // managed directory に Revisor 印の無い pre-push がある = 誰かが手で差し替えた hook。
    // グローバル hook の有無に関わらず黙って上書きしない (元 hook の解決より先に判定する)。
    throw new Error(
      `A non-Revisor pre-push hook already exists and was not overwritten: ${
        existingHookPath
      }`,
    );
  }
  if (sourceDirectory.toLowerCase() === managedDirectory.toLowerCase()) {
    const globalPath = await unconfiguredGit(repoPath, ["config", "--global", "--get", "core.hooksPath"])
      .catch((error) => error.exitCode === 1 ? "" : Promise.reject(error));
    sourceDirectory = globalPath ? resolve(repoPath, globalPath) : null;
  }
  if (sourceDirectory && unsafeOriginalHookDirectory(sourceDirectory, commonDirectory)) {
    throw new Error(`Refusing temporary or Concordia-injected original hooks directory: ${sourceDirectory}`);
  }
  if (existing && !managedExisting && !sourceDirectory) {
    throw new Error(
      `A non-Revisor pre-push hook already exists and was not overwritten: ${
        existingHookPath
      }`,
    );
  }
  if (sourceDirectory && sourceDirectory.toLowerCase() !== managedDirectory.toLowerCase()) {
    let entries = [];
    try {
      entries = await readdir(sourceDirectory, { withFileTypes: true });
    } catch (error) {
      if (error?.code !== "ENOENT") throw error;
    }
    for (const entry of entries) {
      if (!entry.isFile() || entry.name === "pre-push") continue;
      const originalPath = resolve(sourceDirectory, entry.name);
      try { await access(originalPath, constants.X_OK); } catch { continue; }
      const proxyPath = resolve(managedDirectory, entry.name);
      await writeFile(proxyPath, [
        "#!/bin/sh",
        `if [ -x ${shellQuote(originalPath)} ]; then exec ${shellQuote(originalPath)} "$@"; fi`,
        "",
      ].join("\n"), { encoding: "utf8", mode: 0o755 });
      await chmod(proxyPath, 0o755);
    }
  }
  for (const entry of await readdir(managedDirectory, { withFileTypes: true })) {
    if (!entry.isFile() || entry.name === "pre-push" || entry.name.includes(".bak-")) continue;
    if (!sourceDirectory || !(await existingFile(resolve(sourceDirectory, entry.name)))) {
      await unlink(resolve(managedDirectory, entry.name));
    }
  }
  await writeManagedHook({
    hookPath,
    originalHookPath: sourceDirectory && await existingFile(resolve(sourceDirectory, "pre-push"))
      ? resolve(sourceDirectory, "pre-push") : null,
    cliPath,
    statePath,
    repoPath,
    nodePath,
  });
  await git(repoPath, ["config", "--local", "core.hooksPath", managedDirectory]);
  return hookPath;
}
// @ts-expect-error augur-inject
installPushGuard = contract(installPushGuard, { ...augurContract_02932a3a, contractId: 'C-5', mode: 'observe', sample: 1, where: 'src/push-guard.mjs:73', rule: 'contract-wrap', id: '02932a3a' }); /* augur-inject:contract-wrap:02932a3a */

async function writeManagedHook({
  hookPath,
  originalHookPath,
  cliPath,
  statePath,
  repoPath,
  nodePath,
}) {
  const revisorCommand = `${shellQuote(nodePath)} ${shellQuote(cliPath)} guard-push --repo ${
    shellQuote(repoPath)
  } --state ${shellQuote(statePath)} "$@"`;
  const script = originalHookPath
    ? [
        "#!/bin/sh",
        MANAGED_MARKER,
        `# Revisor original pre-push: ${JSON.stringify(originalHookPath)}`,
        'input="${TMPDIR:-/tmp}/revisor-pre-push-$$"',
        'trap \'rm -f "$input"\' EXIT HUP INT TERM',
        'cat > "$input" || exit 1',
        `${shellQuote(originalHookPath)} "$@" < "$input" || exit $?`,
        `${revisorCommand} < "$input"`,
        "exit $?",
        "",
      ].join("\n")
    : [
    "#!/bin/sh",
    MANAGED_MARKER,
        "# Revisor original pre-push: null",
        `exec ${revisorCommand}`,
    "",
  ].join("\n");
  await mkdir(dirname(hookPath), { recursive: true });
  await writeFile(hookPath, script, { encoding: "utf8", mode: 0o755 });
  await chmod(hookPath, 0o755);
  await access(hookPath);
  return hookPath;
}

function parsePushLines(input) {
  return input
    .split(/\r?\n/)
    .filter(Boolean)
    .map((line) => {
      const [localRef, localSha, remoteRef, remoteSha] = line.trim().split(/\s+/);
      return { localRef, localSha, remoteRef, remoteSha };
    })
    .filter((record) =>
      record.localRef && record.localSha && record.remoteRef && record.remoteSha);
}

export async function guardMainPush({
  repoPath,
  input,
  now = () => new Date().toISOString(),
  env = process.env,
  authorizedPublication = env.REVISOR_PUBLISHING === "1",
  authorizedBranchPublication = env[BRANCH_PUSH_ENV_FLAG] === "1",
  // pre-push arguments: the remote name (or URL) and the URL being pushed to.
  destinations = [],
  // 登録の照会と判定結果の記録の口。 hook は AI セッションのシェルからも走るので状態 DB を
  // 開かず、サーバの API を通す (spec/feature/db-access-boundary.md)。 サーバに届かないときは
  // 照会できないので push を通さない (fail closed)。
  store = new ApiRepositoryRegistry({ api: createRevisorApiClient({ env }) }),
}) {
  const repository = await store.findRepositoryByPath(repoPath);
  if (!repository) throw new Error(`Repository is not registered in Revisor: ${repoPath}`);
  const githubWorkflow = resolveRepositoryWorkflow(repository, env) === WORKFLOW_GITHUB;
  const allowsBranchPush = githubWorkflow || authorizedBranchPublication;
  const pushes = parsePushLines(input);
  const branchPushes = pushes.filter((record) =>
    record.remoteRef.startsWith("refs/heads/")
    && record.remoteRef !== `refs/heads/${repository.baseRef}`
    && !ZERO_SHA.test(record.localSha));
  // Use the registry workflow; Revisor publication still needs explicit ownership.
  const blockedRefs = allowsBranchPush
    ? []
    : branchPushes.map((record) => record.remoteRef);
  const checkedAt = now();
  if (blockedRefs.length > 0) {
    await store.updatePushGuard(repository.repository, {
      status: "branch_push_blocked",
      checkedAt,
      blockedRefs,
      scannedAddedLines: 0,
      findings: [],
    });
    return {
      allowed: false,
      amendRequired: false,
      repository: repository.repository,
      blockedRefs,
      findings: [],
      scannedAddedLines: 0,
    };
  }
  const mainPushes = pushes.filter((record) =>
    record.remoteRef === `refs/heads/${repository.baseRef}`
    && !ZERO_SHA.test(record.localSha));
  const tagPushes = pushes.filter((record) => record.remoteRef.startsWith("refs/tags/"));
  if ((mainPushes.length > 0 || tagPushes.length > 0) && !githubWorkflow && !authorizedPublication) {
    await store.updatePushGuard(repository.repository, {
      status: "revisor_publication_required",
      checkedAt,
      scannedAddedLines: 0,
      findings: [],
    });
    return {
      allowed: false,
      amendRequired: false,
      publicationRequired: true,
      repository: repository.repository,
      findings: [],
      scannedAddedLines: 0,
    };
  }
  let scannedAddedLines = 0;
  const findings = [];
  // Ordinary GitHub pushes still scan outgoing history, including tag targets.
  // New refs skip commits the destination remote already has (e.g. a release
  // tag on published history); an unresolved destination scans everything.
  const scannedPushes = pushes.filter((record) => !ZERO_SHA.test(record.localSha));
  const remotes = scannedPushes.length > 0
    ? await resolveDestinationRemotes(repoPath, destinations) : [];
  for (const record of scannedPushes) {
    const result = await scanOutgoingHistory(repoPath, record, {
      repository: repository.repository, env, remotes,
    });
    scannedAddedLines += result.scannedAddedLines;
    findings.push(...result.findings);
  }
  if (findings.length > 0) {
    await store.updatePushGuard(repository.repository, {
      status: "amend_required",
      checkedAt,
      scannedAddedLines,
      findings,
    });
    return {
      allowed: false,
      amendRequired: true,
      repository: repository.repository,
      findings,
      scannedAddedLines,
    };
  }
  await store.updatePushGuard(repository.repository, {
    status: "safe",
    checkedAt,
    scannedAddedLines,
    findings: [],
  });
  return {
    allowed: true,
    amendRequired: false,
    repository: repository.repository,
    findings: [],
    scannedAddedLines,
  };
}
