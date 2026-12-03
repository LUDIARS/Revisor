import assert from "node:assert/strict";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { tmpdir } from "node:os";
import test from "node:test";
import { runPlannedTests } from "../src/ci.mjs";
import { runNativeDependencyCheckedTests } from "../src/native-deps-ci.mjs";
import { captureFailedTestOutput } from "../src/test-output.mjs";

test("Augur errors retain bounded redacted diagnostics; passes and empty bundles do not", async () => {
  const root = mkdtempSync(join(tmpdir(), "rv-augur-diagnostics-"));
  try {
    mkdirSync(join(root, ".augur")); writeFileSync(join(root, ".augur/tests.jsonl"), "{}\n");
    const augurFolder = join(root, "augur"); mkdirSync(join(augurFolder, "bin"), { recursive: true });
    writeFileSync(join(augurFolder, "bin/augur.mjs"), "");
    const failed = { ok: false, exitCode: 2, stdout: "", stderr: "error: database is locked\n" };
    const responses = {
      missing: failed,
      passed: { ok: true, exitCode: 0, stdout: JSON.stringify({ runId: "r-pass", status: "passed", summary: { total: 1, passed: 1, failed: 0 } }), stderr: "do not retain" },
      empty: { ok: true, exitCode: 0, stdout: '{"empty":true}', stderr: "do not retain" },
      failed: { ok: false, exitCode: 1, stdout: JSON.stringify({ runId: "r-fail", status: "failed", summary: { total: 1, passed: 0, failed: 1 } }), stderr: "assertion failed" },
    };
    const results = await runPlannedTests({ worktreePath: root, augurFolder,
      testCases: [{ name: "unit", command: "node", args: [], cwd: "." }],
      plan: { testSelection: { selected: ["unit"], skipped: [] } }, targetDomains: Object.keys(responses),
      execute: async ({ args }) => responses[args[args.indexOf("--bundle") + 1].slice(7)],
    });
    assert.equal(results[0].status, "error"); assert.equal(results[0].runId, null);
    assert.deepEqual(results[0].output, captureFailedTestOutput(failed));
    assert.equal(results[1].output, undefined); assert.equal(results[2].output, undefined);
    assert.equal(results[3].status, "failed"); assert.match(results[3].output.text, /assertion failed/);
  } finally { rmSync(root, { recursive: true, force: true }); }
});

test("uses the registered timeout through native checks and ignores checkout timeout settings", async (t) => {
  const root = mkdtempSync(join(tmpdir(), "rv-augur-timeout-"));
  t.after(() => rmSync(root, { recursive: true, force: true }));
  mkdirSync(join(root, ".augur"));
  writeFileSync(join(root, ".augur", "tests.jsonl"), "{}\n");
  writeFileSync(join(root, ".augur", "tests.config.json"), '{"augur_block_timeout_ms":1}\n');
  const augurFolder = join(root, "augur");
  mkdirSync(join(augurFolder, "bin"), { recursive: true });
  writeFileSync(join(augurFolder, "bin", "augur.mjs"), "");
  for (const [registered, expectedMs, expectedMinutes] of [[undefined, 1_800_000, 30], [3_600_000, 3_600_000, 60]]) {
    const invocations = [];
    const checks = await runNativeDependencyCheckedTests({
      worktreePath: root,
      augurFolder,
      augurBlockTimeoutMs: registered,
      testCases: [{ name: "unit", command: "node", args: [], cwd: "." }],
      targetDomains: ["dsp", "build-system"],
      execute: async ({ args, timeoutMs }) => {
        invocations.push([args.at(-3), timeoutMs]);
        return {
          ok: false, timedOut: true, exitCode: null, stderr: "process timed out",
          stdout: '{"runId":"partial","summary":{"total":1},"status":"passed"}',
        };
      },
    }, { check: async () => null });
    assert.deepEqual(invocations, [["domain:dsp", expectedMs], ["domain:build-system", expectedMs]]);
    for (const [index, domain] of ["dsp", "build-system"].entries()) {
      assert.equal(checks[index].status, "error");
      assert.equal(checks[index].runId, null);
      assert.equal(checks[index].reason, `動作ブロック (${domain}) は ${expectedMinutes} 分の持ち時間で打ち切られました`);
    }
  }
});
