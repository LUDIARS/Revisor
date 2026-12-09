#!/usr/bin/env node
// 既存の状態 DB に保存期間を当てる運用者の道具 (spec/feature/state-retention.md)。
// Revisor のサービスもコードもこれを自動では走らせない。 使い方は引数なしで表示する。
import { formatRetentionResult, RetentionToolError, runRetentionTool } from "../src/retention/state-retention-tool.mjs";

try {
  const { options, result } = await runRetentionTool(process.argv.slice(2));
  process.stdout.write(`${options.json ? JSON.stringify(result, null, 2) : formatRetentionResult(result)}\n`);
} catch (error) {
  process.stderr.write(`${error instanceof RetentionToolError ? error.message : `state-retention failed: ${error?.message ?? error}`}\n`);
  process.exitCode = 1;
}
