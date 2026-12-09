#!/usr/bin/env node
// 状態 DB を SQLite と Postgres の間で写す運用者の道具 (spec/feature/state-db-copy.md)。
// Revisor のサービスもコードもこれを自動では走らせない。 使い方は引数なしで表示する。
// 接続 URL は env REVISOR_COPY_DATABASE_URL から読む (コマンドラインに置かない)。
import { formatStateCopyResult, runStateCopyTool, StateCopyToolError } from "../src/state-copy/state-copy-tool.mjs";

try {
  const { options, result, ok } = await runStateCopyTool(process.argv.slice(2));
  process.stdout.write(`${options.json ? JSON.stringify(result, null, 2) : formatStateCopyResult(result)}\n`);
  if (!ok) process.exitCode = 1;
} catch (error) {
  process.stderr.write(`${error instanceof StateCopyToolError ? error.message : `state-db-copy failed: ${error?.message ?? error}`}\n`);
  process.exitCode = 1;
}
