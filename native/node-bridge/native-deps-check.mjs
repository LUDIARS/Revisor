#!/usr/bin/env node
// The C++ dependency row (src/native-deps/run.mjs) for the C++ worker, until stage 6 of
// spec/plan/native-migration.md decides whether it moves to C++ or stays a Node child.
//
// Usage: node native/node-bridge/native-deps-check.mjs --repo <worktree> [--base <merge base>]
// Prints one line: {"started": boolean, "row": <the row or null>}.
import { resolve } from "node:path";
import { runNativeDependencyCheck } from "../../src/native-deps/run.mjs";

const args = process.argv.slice(2);
const scoped = args.length === 4 && args[2] === "--base";
if ((args.length !== 2 && !scoped) || args[0] !== "--repo") {
  process.stderr.write("Usage: native-deps-check --repo <repository> [--base <ref>]\n");
  process.exitCode = 2;
} else {
  let started = false;
  const row = await runNativeDependencyCheck({
    worktreePath: resolve(args[1]),
    mergeBase: scoped ? args[3] : undefined,
    onCheckStarted: async () => { started = true; },
  });
  process.stdout.write(`${JSON.stringify({ started, row })}\n`);
}
