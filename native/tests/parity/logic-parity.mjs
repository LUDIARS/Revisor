#!/usr/bin/env node
// Stage 1 parity: runs the same inputs through the Node modules and `revisor-native eval`, and
// fails on any difference (value, or thrown error name and message).
//
//   node native/tests/parity/logic-parity.mjs [--bin <revisor-native>] [--repo <git checkout>]... [--commits <n>]
//
// Inputs: hand-written edge cases, every path tracked in this repository and each --repo, and the
// patches of their last --commits commits (default 40), which feed the diff scanners and
// classifyChange. Nothing is written anywhere; findings carry no matched values.
import { execFileSync, spawnSync } from "node:child_process";
import { existsSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import * as leakage from "../../../src/leakage.mjs";
import * as leakExclusions from "../../../src/leak-exclusions.mjs";
import * as languages from "../../../src/praesidium/languages.mjs";
import * as classification from "../../../src/change-classification.mjs";
import * as hostPolicy from "../../../src/host-policy.mjs";

const here = dirname(fileURLToPath(import.meta.url));
const repoRoot = resolve(here, "../../..");

function parseArgs(argv) {
  const options = { bin: process.env.REVISOR_NATIVE_BIN ?? "", repos: [repoRoot], commits: 40 };
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === "--bin") options.bin = argv[++i];
    else if (argv[i] === "--repo") options.repos.push(resolve(argv[++i]));
    else if (argv[i] === "--commits") options.commits = Number(argv[++i]);
    else throw new Error(`unknown argument: ${argv[i]}`);
  }
  if (!options.bin) {
    const exe = process.platform === "win32" ? "revisor-native.exe" : "revisor-native";
    options.bin = [join(repoRoot, "native", "build", exe), join(repoRoot, "native", "build", "Release", exe)]
      .find((candidate) => existsSync(candidate)) ?? "";
  }
  if (!options.bin || !existsSync(options.bin)) throw new Error("revisor-native not found: pass --bin or set REVISOR_NATIVE_BIN");
  return options;
}

const MODULES = {
  leakage,
  "leak-exclusions": leakExclusions,
  languages,
  "change-classification": classification,
  "host-policy": hostPolicy,
};

function runNode(fn, args) {
  const [moduleName, exportName] = fn.split(".");
  try {
    const value = MODULES[moduleName][exportName](...args);
    // A language row carries its RegExp; eval returns the row without it.
    if (fn === "languages.nativeLanguage" && value) {
      const { pattern: _pattern, ...row } = value;
      return { ok: true, value: row };
    }
    return { ok: true, value: value === undefined ? null : value };
  } catch (error) {
    return { ok: false, error: { name: error?.name ?? "Error", message: String(error?.message ?? error) } };
  }
}

// Differences the port keeps on purpose. Each is listed in spec/plan/native-migration.md.
const KNOWN_DIFFERENCES = [
  {
    // Lapilli's URL parser refuses non-ASCII host names instead of converting them to punycode,
    // so a non-ASCII allowed host is rejected (stricter than Node, never looser).
    why: "IDNA host names",
    matches: (call) => call.fn.startsWith("host-policy.")
      && JSON.stringify(call.args).match(/[^\x00-\x7f]/u) !== null,
  },
];

function canonical(value) {
  if (Array.isArray(value)) return value.map(canonical);
  if (value && typeof value === "object") {
    return Object.fromEntries(Object.keys(value).sort().map((key) => [key, canonical(value[key])]));
  }
  return value;
}

function git(repo, args) {
  return execFileSync("git", ["-C", repo, ...args], { encoding: "utf8", maxBuffer: 512 * 1024 * 1024 });
}

function trackedPaths(repo) {
  return git(repo, ["ls-files", "-z"]).split("\0").filter(Boolean);
}

function recentPatches(repo, count) {
  if (count <= 0) return [];
  const hashes = git(repo, ["log", `-n${count}`, "--format=%H"]).split("\n").filter(Boolean);
  return hashes.map((hash) => {
    const diff = git(repo, ["show", "--format=", "--no-color", "--no-ext-diff", hash]);
    const paths = git(repo, ["show", "--format=", "--name-only", "-z", hash]).split("\0").filter(Boolean);
    return { diff, paths };
  });
}

const EDGE_PATHS = [
  "", "CMakeLists.txt", "a/node_modules/b/CMakeLists.txt", "cmake/x.cmake.in", "build/single_file_libs/zstd.c",
  "build/single_file_libs/combine.sh", "node_modules/build/x.sh", "out/x.py", "dist/server.js", "report/index.html",
  "src/report/generator.ts", "requirements.txt", "test-requirements.txt", "docs/system-requirements.txt",
  "requirements/base.txt", "conanfile.txt", "third_party/zlib.zip", "img/x.zip", "spec/domains.yaml", "spec/x.mjs",
  ".anatomia/layers.json", "README.MD", "a.C", "a.M", "a.mm", "a.c++", "m.ixx", "x.inc", "x.def", "x.H", "x.tcc",
  "src/main.cpp", "src/gtest_main.cc", "tests/main.cpp", "MyAppTests/main.m", "contests/main.cpp", "src/WinMain.cpp",
  "app/Info.plist.in", "app.entitlements", "bin/revisor", "src/cli.mjs", "src/ui-board.mjs", "web/components/x.tsx",
  ".github/workflows/ci.yml", "docker-compose.dev.yml", "CMakePresets.json", "CMakeUserPresets.json",
  ".env", ".env.example", ".env.local", "id_ed25519", "secrets.yaml", "service-account-prod.json", "cert.p12",
  "migrations/001.sql", "db/schema.prisma", "x.tfvars", "Dockerfile", "Makefile", "GNUmakefile", "BUILD.bazel",
  "package.json", "package-lock.json", "pnpm-lock.yaml", "Cargo.toml", "go.sum", "vcpkg.json", "x.min.js",
  "a\\b\\fixtures\\c.json", "src/__tests__/a.js", "lib/a.spec.ts", "lib/a_test.go", ".editorconfig", ".npmrc",
  "x.jsonl", "x.json5", "x.properties", "x.lock", "deps/x.tgz", "日本語/README.md", "src/ファイル.cpp",
  `${"a/".repeat(2000)}x.cpp`, `${"spec/".repeat(500)}x.yaml`,
];

const EDGE_TEXTS = [
  "", "plain text", "-----BEGIN OPENSSH PRIVATE KEY-----", `ghp_${"a".repeat(24)}`, `github_pat_${"A1_".repeat(10)}`,
  "AKIAABCDEFGHIJKLMNOP", "xASIAABCDEFGHIJKLMNOP", `sk-proj-${"x".repeat(30)}`, "xoxb-12345-abcdef",
  "https://discord.com/api/webhooks/123/abcdefghijklmnop", 'password: "Zx9!qwertyuiopasdf"',
  'api_key = "abcdefghijklmnopqrstuvwxyz12"', 'token: "your-token-is-long-enough"', 'secret="${process.env.SECRET_VALUE}"',
  "client-secret: '<placeholder-value-here>'", 'PASSWORD = "ａｂｃｄｅｆｇｈｉｊｋｌｍｎｏｐ"', 'token: "😀😀😀😀😀😀😀😀😀"',
  "a\r\nb\nghp_aaaaaaaaaaaaaaaaaaaaaaaa\r\n", `${"ghp_aaaaaaaaaaaaaaaaaaaaaaaa\n".repeat(150)}`,
];

const EDGE_HOSTS = [
  "", " ", "localhost", "LocalHost:4240", "127.0.0.1", "127.1", "0x7f.1", "[::1]", "[::1]:80", "::1", "example.com.",
  "*", "a/b", "a\\b", "a?b", "a#b", "user@host", "http://x", "dev pc", "dev-pc:4240", "bücher.de", "x".repeat(300),
  "a..b", "[fe80::1%25eth0]", "999.1.1.1",
];

function buildCalls(options) {
  const calls = [];
  const paths = new Set(EDGE_PATHS);
  const patches = [];
  for (const repo of options.repos) {
    for (const path of trackedPaths(repo)) paths.add(path);
    patches.push(...recentPatches(repo, options.commits));
  }
  for (const path of paths) {
    calls.push({ fn: "change-classification.classifyPath", args: [path] });
    calls.push({ fn: "languages.nativeLanguage", args: [path] });
    calls.push({ fn: "languages.isPolicySource", args: [path] });
    calls.push({ fn: "leak-exclusions.isGeneratedReportPath", args: [path] });
    calls.push({ fn: "leak-exclusions.isTestPath", args: [path] });
    calls.push({ fn: "leakage.scanTextForLeaks", args: [path, "path"] });
  }
  for (const text of EDGE_TEXTS) {
    calls.push({ fn: "leakage.redactSecretLines", args: [text] });
    calls.push({ fn: "leakage.scanTextForLeaks", args: [text] });
    calls.push({ fn: "leakage.scanAddedDiffForLeaks", args: [`+++ b/x.txt\n@@ -1 +1,9 @@\n${text.split("\n").map((l) => `+${l}`).join("\n")}`] });
  }
  calls.push({ fn: "leakage.scanTextForLeaks", args: [42] });
  calls.push({ fn: "leakage.scanAddedDiffForLeaks", args: [null] });
  calls.push({ fn: "leakage.redactSecretLines", args: [7] });
  for (const { diff, paths: changed } of patches) {
    calls.push({ fn: "leakage.scanAddedDiffForLeaks", args: [diff] });
    calls.push({ fn: "change-classification.diffLineStats", args: [diff] });
    calls.push({ fn: "change-classification.classifyChange", args: [{ changedPaths: changed, unifiedDiff: diff }] });
    calls.push({ fn: "change-classification.isDocsOnlyChange", args: [changed] });
    calls.push({ fn: "change-classification.isDocsOrConfigOnlyChange", args: [changed] });
    calls.push({ fn: "change-classification.isDependencyOnlyChange", args: [changed, changed.filter((p) => p.startsWith("lib/"))] });
  }
  const edge = [...EDGE_PATHS];
  for (let i = 0; i + 3 <= edge.length; i += 3) {
    const group = edge.slice(i, i + 3);
    calls.push({ fn: "change-classification.classifyChange", args: [{ changedPaths: group, unifiedDiff: "--- a\n+++ b\n+x\n-y\n----\n", gitlinkPaths: [group[0]] }] });
    calls.push({ fn: "change-classification.isDocsOrConfigOnlyChange", args: [group] });
  }
  calls.push({ fn: "change-classification.classifyChange", args: [{}] });
  for (const host of EDGE_HOSTS) {
    calls.push({ fn: "host-policy.isLoopbackHost", args: [host] });
    calls.push({ fn: "host-policy.isAllowedHost", args: [host, ["dev-pc", "example.com"]] });
    calls.push({ fn: "host-policy.isLoopbackAddress", args: [host] });
    calls.push({ fn: "host-policy.normalizeAllowedHosts", args: [[host]] });
  }
  calls.push({ fn: "host-policy.normalizeAllowedHosts", args: [Array.from({ length: 65 }, (_, i) => `h${i}`)] });
  calls.push({ fn: "host-policy.normalizeAllowedHosts", args: ["x"] });
  return calls;
}

function main() {
  const options = parseArgs(process.argv.slice(2));
  const calls = buildCalls(options);
  const started = Date.now();
  const native = spawnSync(options.bin, ["eval"], { input: JSON.stringify(calls), encoding: "utf8", maxBuffer: 1024 * 1024 * 1024 });
  if (native.status !== 0) {
    process.stderr.write(native.stderr);
    throw new Error(`revisor-native eval exited with ${native.status}`);
  }
  const nativeMs = Date.now() - started;
  const results = JSON.parse(native.stdout);
  if (results.length !== calls.length) throw new Error(`revisor-native returned ${results.length} results for ${calls.length} calls`);
  const nodeStarted = Date.now();
  const mismatches = [];
  const known = [];
  const perFunction = new Map();
  calls.forEach((call, index) => {
    const expected = runNode(call.fn, call.args);
    const actual = results[index];
    const same = JSON.stringify(canonical(expected)) === JSON.stringify(canonical(actual));
    const stats = perFunction.get(call.fn) ?? { calls: 0, mismatches: 0 };
    stats.calls += 1;
    const knownDifference = same ? null : KNOWN_DIFFERENCES.find((entry) => entry.matches(call));
    if (knownDifference) known.push({ fn: call.fn, why: knownDifference.why });
    else if (!same) {
      stats.mismatches += 1;
      mismatches.push({ fn: call.fn, args: JSON.stringify(call.args).slice(0, 300), expected: JSON.stringify(expected).slice(0, 400), actual: JSON.stringify(actual).slice(0, 400) });
    }
    perFunction.set(call.fn, stats);
  });
  const nodeMs = Date.now() - nodeStarted;
  for (const [fn, stats] of [...perFunction].sort(([a], [b]) => a.localeCompare(b))) {
    console.log(`${stats.mismatches === 0 ? "ok  " : "FAIL"} ${fn}: ${stats.calls} calls${stats.mismatches ? `, ${stats.mismatches} different` : ""}`);
  }
  console.log(`${calls.length} calls, ${mismatches.length} different, ${known.length} known differences (native ${nativeMs} ms, node ${nodeMs} ms)`);
  for (const entry of known) console.log(`known: ${entry.fn} (${entry.why})`);
  for (const mismatch of mismatches.slice(0, 20)) console.log(JSON.stringify(mismatch));
  process.exitCode = mismatches.length === 0 ? 0 : 1;
}

main();
