#!/usr/bin/env node
// 二重書きの毎晩の比較の結果を見る運用者の道具 (spec/feature/state-db-dual-write.md)。
// 保存した結果のファイルを読むだけで、DB は開かない。 使い方は引数なしで表示する。
import {
  DualWriteStatusToolError,
  formatDualWriteStatus,
  runDualWriteStatusTool,
} from "../src/dual-write/dual-write-status-tool.mjs";

try {
  const { options, result } = runDualWriteStatusTool(process.argv.slice(2));
  process.stdout.write(`${options.json ? JSON.stringify(result, null, 2) : formatDualWriteStatus(result)}\n`);
} catch (error) {
  process.stderr.write(`${error instanceof DualWriteStatusToolError ? error.message : `state-dual-write failed: ${error?.message ?? error}`}\n`);
  process.exitCode = 1;
}
