#!/usr/bin/env node
// Stage 4f parity for the operator's retention tool: `node scripts/state-retention.mjs` and
// `revisor-native state-retention` get the same arguments on copies of one seeded state DB, and
// their exit codes, stdout and stderr must agree. The SQLite file sizes (file.*, before.*,
// after.*) depend on when each SQLite checkpoints, so they compare as numbers only.
//
//   node native/tests/parity/retention-tool-parity.mjs --bin <build>/revisor-native
import { spawnSync } from "node:child_process";
import { copyFileSync, cpSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}
const { LocalPrStore } = await load("src/state-store.mjs");
const { JobStore } = await load("src/job-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const { tryAcquireLock } = await load("src/file-lock.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";
const nodeImport = process.env.PARITY_NODE_IMPORT ? ["--import", process.env.PARITY_NODE_IMPORT] : [];

async function seed(directory) {
  let clock = Date.parse("2026-01-01T00:00:00.000Z");
  let id = 0;
  const options = {
    path: join(directory, "revisor.db"),
    database: resolveDbTarget({}),
    legacyPath: join(directory, "revisor.state.json"),
    now: () => new Date(clock += 86_400_000).toISOString(),
    createId: () => `id-${++id}`,
  };
  const store = new LocalPrStore(options);
  const jobs = new JobStore({ ...options, legacyPath: join(directory, "revisor.jobs.json") });
  await store.registerRepository({ repository: "Example/Tool", rootPath: "/srv/example-tool", baseRef: "main", testCases: [] });
  const base = { repository: "Example/Tool", author: "author", headRef: "feat/x", baseRef: "main", baseSha: "b".repeat(40), body: "本文" };
  for (const [index, status] of ["merged", "closed", "open", "merged", "closed"].entries()) {
    const pr = await store.createPullRequest({ ...base, title: `PR ${index}`, status, checkStatus: "test_ok",
      headSha: String(index + 1).repeat(40), reviewedHeadSha: String(index + 1).repeat(40),
      anatomia: { quality: { complexity: { score: index } } }, reviewReport: { version: 1, entries: [{ id: `e${index}` }] } });
    if (status === "open") {
      await jobs.enqueue({ localPrId: pr.id, repository: "Example/Tool", number: pr.number, headSha: pr.headSha });
    }
  }
  await jobs.close();
  await store.close();
}

const seedDirectory = mkdtempSync(join(tmpdir(), "revisor-retention-seed-"));
await seed(seedDirectory);

function fresh() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-retention-case-"));
  cpSync(seedDirectory, directory, { recursive: true });
  return directory;
}

function run(command, argv, cwd) {
  const result = spawnSync(command[0], [...command.slice(1), ...argv], {
    cwd, encoding: "utf8", env: { PATH: process.env.PATH, HOME: cwd, LANG: "C.UTF-8" },
  });
  return { status: result.status, stdout: sizesMasked(result.stdout), stderr: result.stderr.split("\n").filter((line) => !/ExperimentalWarning|--trace-warnings/.test(line)).join("\n") };
}

function sizesMasked(text) {
  return text
    .replace(/^((?:file|before|after)\.\w+): \d+$/gm, "$1: <n>")
    .replace(/("(?:fileBytes|walBytes|freeBytes)": )\d+/g, "$1<n>");
}

const NOW = "2031-06-01T00:00:00.000Z";
const cases = [
  ["usage", []],
  ["unknown command", ["shrink"]],
  ["no --db", ["report"]],
  ["--db without value", ["report", "--db"]],
  ["unknown option", ["report", "--db", "x.db", "--fast"]],
  ["bad --now", ["report", "--db", "x.db", "--now", "yesterday"]],
  ["apply needs --service-stopped", ["apply", "--db", "x.db"]],
  ["vacuum needs --backup", ["vacuum", "--db", "x.db", "--service-stopped"]],
  ["missing file", ["report", "--db", "missing.db"]],
  ["report", ["report", "--db", "revisor.db", "--now", NOW]],
  ["report json", ["report", "--db", "revisor.db", "--now", NOW, "--json"]],
  ["report before the cutoffs", ["report", "--db", "revisor.db", "--now", "2026-02-01T00:00:00Z"]],
  ["apply under a running worker", ["apply", "--db", "revisor.db", "--service-stopped", "--now", NOW], { worker: true }],
  ["apply", ["apply", "--db", "revisor.db", "--service-stopped", "--now", NOW], { then: ["report", "--db", "revisor.db", "--now", NOW, "--json"] }],
  ["apply json", ["apply", "--db", "revisor.db", "--service-stopped", "--now", "2031-06-01T09:00:00+09:00", "--json"]],
  ["vacuum onto itself", ["vacuum", "--db", "revisor.db", "--service-stopped", "--backup", "revisor.db"]],
  ["vacuum onto the WAL", ["vacuum", "--db", "revisor.db", "--service-stopped", "--backup", "revisor.db-wal"]],
  ["vacuum without a backup file", ["vacuum", "--db", "revisor.db", "--service-stopped", "--backup", "backup.db"]],
  ["vacuum onto a text file", ["vacuum", "--db", "revisor.db", "--service-stopped", "--backup", "notes.txt"], { text: true }],
  ["vacuum", ["vacuum", "--db", "revisor.db", "--service-stopped", "--backup", "backup.db"], { backup: true, then: ["report", "--db", "revisor.db", "--now", NOW] }],
];

let failures = 0;
for (const [label, argv, options = {}] of cases) {
  const outcomes = {};
  for (const [side, command] of [["node", ["node", ...nodeImport, join(repoRoot, "scripts/state-retention.mjs")]], ["native", [bin, "state-retention"]]]) {
    const directory = fresh();
    if (options.backup) copyFileSync(join(directory, "revisor.db"), join(directory, "backup.db"));
    if (options.text) writeFileSync(join(directory, "notes.txt"), "not a database\n");
    const release = options.worker ? tryAcquireLock(join(directory, "revisor.db.worker"), { label: "worker" }) : null;
    const first = run(command, argv, directory);
    release?.();
    const then = options.then ? run(command, options.then, directory) : null;
    outcomes[side] = JSON.stringify({ first, then });
    rmSync(directory, { recursive: true, force: true });
  }
  if (outcomes.node !== outcomes.native) {
    failures += 1;
    console.log(`DIFF ${label}\n  node:   ${outcomes.node.slice(0, 2000)}\n  native: ${outcomes.native.slice(0, 2000)}`);
  } else if (show) {
    console.log(`ok ${label} ${outcomes.node.slice(0, 200)}`);
  }
}
rmSync(seedDirectory, { recursive: true, force: true });
console.log(`retention tool parity: ${cases.length - failures}/${cases.length} cases agree`);
process.exit(failures ? 1 : 0);
