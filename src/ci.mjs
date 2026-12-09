/** @implements SPEC-COMPLETE-DISCORD-REVIEW-REPORT */
import { existsSync } from "node:fs";
import { join, resolve, relative } from "node:path";
import { DEFAULT_AUGUR_BLOCK_TIMEOUT_MS } from "./augur-block-timeout.mjs";
import { isGitCommand } from "./git-runtime.mjs";
import { runProcess } from "./process.mjs";
import { selectedTestCases, skippedTestOutcomes } from "./review-plan.mjs";
import { captureFailedTestOutput } from "./test-output.mjs";
import { contract } from './contract-runtime.mjs'; /* augur-inject:import:61c7a431 */
import augurContract_81e33a0d from '../contracts/run-planned-tests-augur-domain-bundles.contract.mjs'; /* augur-inject:contract-predicate:caf0700f */
import { experienceEvidenceFor } from "./augur-evidence.mjs";
import { runSetupTestCases, setupTestCases } from "./setup-test-cases.mjs";
import { runWithSubmoduleRetry } from "./submodule-retry.mjs";
import { registeredTestEnvironment } from "./test-environment.mjs";
import { testDatabaseEnvironment } from "./db-credentials.mjs";
import { augurBusPlanner } from "./augur-test-buses.mjs";
import augurContract_c75f65cc from '../contracts/augur-block-timeout-outcome.contract.mjs'; /* augur-inject:contract-predicate:08cc204a */

function testCwd(worktreePath, configuredCwd) {
  const path = resolve(worktreePath, configuredCwd);
  const fromRoot = relative(resolve(worktreePath), path);
  if (fromRoot.startsWith("..") || fromRoot === "") {
    if (fromRoot.startsWith("..")) {
      throw new Error(`Test cwd escapes the review worktree: ${configuredCwd}`);
    }
  }
  return path;
}

export function configuredProcess(test, cwd, env, platform = process.platform) {
  if (platform !== "win32" || isGitCommand(test.command, { platform })) {
    return {
      command: test.command,
      args: test.args,
      cwd,
      timeoutMs: test.timeoutMs,
      env,
    };
  }
  return {
    command: env.ComSpec ?? process.env.ComSpec ?? "cmd.exe",
    args: ["/d", "/s", "/c", test.command, ...test.args],
    cwd,
    timeoutMs: test.timeoutMs,
    env,
  };
}

export async function runRegisteredTests({
  worktreePath,
  testCases,
  env = process.env,
  // テスト用の DB・KVS の URL。 `database: true` の登録テストにだけ渡す。 既定は env か、
  // プロセスの入口で預かった値 (src/db-credentials.mjs)。
  databaseEnv = testDatabaseEnvironment(env),
  execute = runProcess,
  platform = process.platform,
  wait,
  now = () => Date.now(),
  onCheckStarted = async () => {},
  onCheckResult = async () => {},
}) {
  if (!Array.isArray(testCases) || testCases.length === 0) {
    throw new Error("リポジトリに登録テストがありません");
  }
  // 本番向けの NODE_ENV / npm の dev 省略と、DB の役割の印・接続 URL を外す (test-environment.mjs)。
  const testEnv = registeredTestEnvironment(env);
  // DB が要る印の付いた登録テストにだけ、テスト用の URL を付け直す。 本番の URL は渡さない。
  const databaseTestEnv = { ...testEnv, ...databaseEnv };
  const results = [];
  for (const test of testCases) {
    await onCheckStarted({ name: test.name });
    const startedAt = now();
    const invocation = configuredProcess(
      test,
      testCwd(worktreePath, test.cwd),
      test.database === true ? databaseTestEnv : testEnv,
      platform,
    );
    const result = await runWithSubmoduleRetry(invocation, { execute, wait, platform });
    const outcome = {
      name: test.name,
      status: result.ok ? "passed" : "failed",
      exitCode: result.exitCode,
      durationMs: Math.max(0, now() - startedAt),
    };
    // A failure keeps its (redacted, tail-truncated) output: "1 registered test
    // の失敗だけでは、PR の読者が原因を知るために全スイートを再実行することになる
    // locally to learn what a machine already knew. A pass keeps nothing.
    if (!result.ok) {
      const output = captureFailedTestOutput(result);
      if (output) outcome.output = output;
    }
    results.push(outcome);
    await onCheckResult(outcome);
  }
  return results;
}

function targetDomainNames(targetDomains) {
  return [...new Set((Array.isArray(targetDomains) ? targetDomains : [])
    .map((domain) => typeof domain === "string" ? domain : domain?.name)
    .filter((name) => typeof name === "string" && name.trim())
    .map((name) => name.trim()))];
}

function parseRunRecord(stdout) {
  try {
    const record = JSON.parse(stdout);
    return record?.runId && record?.summary ? record : null;
  } catch {
    return null;
  }
}

// `augur tests run --for-revisor --json` reports a domain without registered
// tests as exit 0 with `{"empty":true,...}` (exit 3 is only the non-Revisor form).
function isEmptyBundle(stdout) {
  try {
    return JSON.parse(stdout)?.empty === true;
  } catch {
    return false;
  }
}

export function augurOutcome(domain, result, durationMs, timeoutMs) {
  if (result.timedOut) {
    const name = `動作ブロック (${domain})`;
    const minutes = new Intl.NumberFormat("ja-JP", { maximumSignificantDigits: 3 }).format(timeoutMs / 60_000);
    const output = captureFailedTestOutput(result);
    return {
      name, domain, status: "error", total: 0, passed: 0, failed: 0,
      durationMs, runId: null, exitCode: null,
      reason: `${name} は ${minutes} 分の持ち時間で打ち切られました`,
      ...(output ? { output } : {}),
    };
  }
  const record = parseRunRecord(result.stdout ?? "");
  if (record) {
    const output = record.status === "passed" ? null : captureFailedTestOutput(result);
    return {
      name: `動作ブロック (${domain})`,
      domain,
      status: record.status === "passed" ? "passed" : record.status === "failed" ? "failed" : "error",
      total: record.summary.total,
      passed: record.summary.passed,
      failed: record.summary.failed,
      durationMs: record.durationMs ?? durationMs,
      runId: record.runId,
      exitCode: result.exitCode,
      ...(output ? { output } : {}),
    };
  }
  const stdout = String(result.stdout ?? "").trim();
  if (result.exitCode === 3 || (result.ok && (!stdout || isEmptyBundle(stdout)))) {
    return {
      name: `動作ブロック (${domain})`, domain, status: "skipped", total: 0, passed: 0, failed: 0,
      durationMs, runId: null, exitCode: result.exitCode, reason: `${domain} に登録テストが無い`,
    };
  }
  const output = captureFailedTestOutput(result);
  return {
    name: `動作ブロック (${domain})`, domain, status: "error", total: 0, passed: 0, failed: 0,
    durationMs, runId: null, exitCode: result.exitCode ?? null, reason: `${domain} の動作ブロックを実行できませんでした`,
    ...(output ? { output } : {}),
  };
}
// @ts-expect-error augur-inject
augurOutcome = contract(augurOutcome, { ...augurContract_c75f65cc, contractId: 'C-33', mode: 'observe', sample: 1, where: 'src/ci.mjs:118', rule: 'contract-wrap', id: 'c75f65cc' }); /* augur-inject:contract-wrap:c75f65cc */

function augurBlockName(domain, unit) {
  return unit.bus === null ? domain : `${domain} / ${unit.bus}`;
}

async function runAugurDomainBundles({
  worktreePath, targetDomains, augurFolder, augurBlockTimeoutMs, env, databaseEnv, execute, now, headSha,
}) {
  const cliPath = join(augurFolder, "bin", "augur.mjs");
  const domains = targetDomainNames(targetDomains);
  if (domains.length === 0) {
    return [{
      name: "動作ブロック (対象ドメインなし)", domain: null, status: "error", total: 0, passed: 0, failed: 0,
      durationMs: 0, runId: null, exitCode: null, reason: "対象ドメインを取得できないため動作ブロックを実行できませんでした",
      augurLedgerPresent: true,
    }];
  }
  if (!augurFolder || !existsSync(cliPath)) {
    return domains.map((domain) => ({
      name: `動作ブロック (${domain})`, domain, status: "error", total: 0, passed: 0, failed: 0,
      durationMs: 0, runId: null, exitCode: null, reason: `${domain} の動作ブロックを実行できませんでした`,
    }));
  }
  // DB が要るテスト (台帳の tags の `bus:<名前>`) は、テスト用の URL を挙げた bus で別に走らせ、
  // その単位にだけ URL を渡す (augur-test-buses.mjs)。
  const planFor = augurBusPlanner(worktreePath);
  const units = domains.flatMap((domain) => planFor(domain).map((unit) => ({ domain, ...unit })));
  const outcomes = await Promise.all(units.map(async (unit) => {
    const startedAt = now();
    const result = await execute({
      command: process.execPath,
      args: [
        cliPath, "tests", "run", "--repo", worktreePath, "--bundle", unit.bundle,
        ...(unit.bus === null ? [] : ["--bus", unit.bus]),
        "--for-revisor", "--json",
      ],
      cwd: worktreePath,
      env: unit.database ? { ...env, ...databaseEnv } : env,
      timeoutMs: augurBlockTimeoutMs,
    });
    return augurOutcome(augurBlockName(unit.domain, unit), result, Math.max(0, now() - startedAt), augurBlockTimeoutMs);
  }));
  const experience = typeof headSha === "string"
    ? experienceEvidenceFor({ worktreePath, headSha, runIds: outcomes.map((item) => item.runId) })
    : { status: "unverified", count: 0 };
  return [...outcomes, {
    name: "体験ブロック", status: "skipped", durationMs: 0, experience,
    reason: experience.status === "recorded" ? `evidence ${experience.count} 件` : "未確認",
  }];
}

// 実行しなかった検査も 1 件ずつ進捗へ返す。 報告が沈黙すると、審査報告では開始も結果も
// 無い検査として interrupted に見えてしまう。
async function reportOutcomes(outcomes, onCheckResult) {
  for (const outcome of outcomes) await onCheckResult(outcome);
  return outcomes;
}

// Executes only the cases the review plan selected and records the rest as
// `skipped` with the reason, so the dashboard shows what was not run instead of
// a shorter list that reads like a smaller suite.
export async function runPlannedTests({
  worktreePath,
  testCases,
  plan,
  targetDomains = [],
  headSha = null,
  augurFolder = "",
  augurBlockTimeoutMs = DEFAULT_AUGUR_BLOCK_TIMEOUT_MS,
  env = process.env,
  execute = runProcess,
  now = () => Date.now(),
  onCheckStarted = async () => {},
  onCheckResult = async () => {},
}) {
  if (!Array.isArray(testCases) || testCases.length === 0) {
    throw new Error("リポジトリに登録テストがありません");
  }
  // テスト用の DB・KVS の URL は、外す前に取り分けておき、DB が要るテストにだけ渡す。
  const databaseEnv = testDatabaseEnvironment(env);
  // 準備段・登録テスト・動作ブロックのどれにも本番向けの設定と接続 URL を渡さない (test-environment.mjs)。
  env = registeredTestEnvironment(env);
  const ledgerPresent = existsSync(join(worktreePath, ".augur", "tests.jsonl"));
  // This is an explicit non-code plan, not recovery from a missing code domain.
  // Keep the registered selection (including justified skips) for this route.
  const registeredNonCode = plan?.changeProfile?.codeDomainRequired === false
    && targetDomainNames(targetDomains).length === 0;
  if (ledgerPresent && !registeredNonCode) {
    // The bundles run the repository's own runner from the review checkout, so
    // its registered preparation steps must run first (see setup-test-cases.mjs).
    const setup = await runSetupTestCases({
      testCases: setupTestCases(testCases),
      runCase: (testCase) => runRegisteredTests({
        worktreePath, testCases: [testCase], env, databaseEnv, execute, now, onCheckStarted, onCheckResult,
      }),
    });
    if (!setup.ok) return setup.results;
    // 動作ブロックは 1 ドメインずつ並行に走り、返るまで個別の結果を持たない。
    // 返ってから 1 件ずつ返し、検査の粒度を報告に残す。
    const bundles = await runAugurDomainBundles({
      worktreePath, targetDomains, augurFolder, augurBlockTimeoutMs, env, databaseEnv, execute, now, headSha,
    });
    return [...await reportOutcomes(bundles, onCheckResult), ...setup.results];
  }
  const selected = selectedTestCases(plan, testCases);
  const executed = selected.length > 0
    ? await runRegisteredTests({
      worktreePath, testCases: selected, env, databaseEnv, execute, now, onCheckStarted, onCheckResult,
    })
    : [];
  let results = [...executed, ...skippedTestOutcomes(plan)];
  if (ledgerPresent) {
    results = results.map((result) => ({
      ...result, augurLedgerPresent: true, testSelectionMode: "registered-non-code",
    }));
  } else if (results.length > 0) {
    results[0] = { ...results[0], advisory: "Augur 台帳未整備 (全体スイートを実行)" };
  }
  await reportOutcomes(results.slice(executed.length), onCheckResult);
  return results;
}
// @ts-expect-error augur-inject
runPlannedTests = contract(runPlannedTests, { ...augurContract_81e33a0d, contractId: 'C-9', mode: 'observe', sample: 1, where: 'src/ci.mjs:76', rule: 'contract-wrap', id: '81e33a0d' }); /* augur-inject:contract-wrap:81e33a0d */

// A skipped case is not a failure: the plan decided the change does not need it.
// Only an actual failing run blocks. An empty result set is still not a pass —
// a repository always has at least one registered case, so nothing to report
// means the run did not happen rather than that it succeeded.
export function testsPassed(results) {
  return Array.isArray(results)
    && results.length > 0
    && results.every((result) => result.status === "passed" || result.status === "skipped");
}
