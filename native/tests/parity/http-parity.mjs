#!/usr/bin/env node
// Stage 4 parity for the HTTP layer: runs the Node tests that drive createRequestHandler /
// createUiRequestHandler (and http/cases.test.mjs) with every handler wrapped by
// http/recorder.mjs, which sends each request a test makes to `revisor-native serve-bridge`
// as well, answers its service calls from what the Node handler's services did, and compares
// status, headers, body, the calls and the config the request leaves. The WebSocket upgrade is
// compared on real sockets (http/websocket.mjs).
//
//   node native/tests/parity/http-parity.mjs --bin <build>/revisor-native
//
// PARITY_SHOW=1 prints every request. Known differences (spec/plan/native-migration.md): the
// native server sends Content-Length (node:http chunks), answers a Host that `new URL` rejects
// with 400 (node:http leaves the promise rejected) and refuses bodies over 2 MiB with 413.
import { spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, existsSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const repoRoot = resolve(here, "../../..");
const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);

const files = [
  "test/server.test.mjs",
  "test/server-cli-api.test.mjs",
  "test/server-repository-changes.test.mjs",
  "test/server-service-versions.test.mjs",
  "test/ui-server-allowed-hosts.test.mjs",
  "test/ui-server-health.test.mjs",
  "test/external-verification.test.mjs",
  "native/tests/parity/http/cases.test.mjs",
].filter((file) => existsSync(join(repoRoot, file)));

const work = mkdtempSync(join(tmpdir(), "revisor-http-parity-"));
const reportPath = join(work, "report.jsonl");
const env = { ...process.env, PARITY_BIN: bin, PARITY_REPORT: reportPath };
for (const name of Object.keys(env)) {
  if (name.startsWith("REVISOR_") || name === "EXCUBITOR_SERVICE_VERSION" || name === "npm_package_version") delete env[name];
}
const run = spawnSync(process.execPath, [
  "--import", join(here, "http/register.mjs"),
  "--test", "--test-concurrency=1", "--test-reporter=dot", ...files,
], { cwd: repoRoot, env, stdio: ["ignore", "pipe", "inherit"], encoding: "utf8" });

const entries = existsSync(reportPath)
  ? readFileSync(reportPath, "utf8").split("\n").filter(Boolean).map((line) => JSON.parse(line))
  : [];
const keep = process.argv.indexOf("--report");
if (keep !== -1 && process.argv[keep + 1]) writeFileSync(process.argv[keep + 1], entries.map((entry) => JSON.stringify(entry)).join("\n") + "\n");
rmSync(work, { recursive: true, force: true });

const { runWebSocketParity } = await import("./http/websocket.mjs");
const sockets = await runWebSocketParity(bin);
for (const result of sockets.filter((entry) => !entry.ok)) {
  console.log(`DIFF websocket: ${result.name}`);
  console.log(`  node:   ${JSON.stringify(result.node).slice(0, 2000)}`);
  console.log(`  native: ${JSON.stringify(result.native).slice(0, 2000)}`);
}
const socketFailures = sockets.filter((entry) => !entry.ok).length;
console.log(`websocket parity: ${sockets.length - socketFailures}/${sockets.length} exchanges agree`);

const compared = entries.filter((entry) => entry.ok !== undefined);
const skipped = entries.filter((entry) => entry.skipped);
const failed = compared.filter((entry) => !entry.ok);
for (const entry of failed) {
  console.log(`DIFF ${entry.method} ${entry.url} (${entry.test})`);
  for (const difference of entry.differences) console.log(`  ${JSON.stringify(difference).slice(0, 2000)}`);
}
for (const entry of skipped) console.log(`skip ${entry.url} (${entry.test}): ${entry.skipped}`);
const byStatus = new Map();
for (const entry of compared) byStatus.set(entry.status, (byStatus.get(entry.status) ?? 0) + 1);
console.log(`statuses: ${[...byStatus].sort(([a], [b]) => a - b).map(([status, count]) => `${status}×${count}`).join(" ")}`);
console.log(`http parity: ${compared.length - failed.length}/${compared.length} requests agree, ${skipped.length} skipped`
  + (run.status === 0 ? "" : " (the Node tests themselves failed)"));
if (run.status !== 0) process.stdout.write(run.stdout.split("\n").slice(-40).join("\n") + "\n");
process.exit(failed.length || socketFailures || compared.length === 0 ? 1 : 0);
