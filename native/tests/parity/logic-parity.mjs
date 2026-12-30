#!/usr/bin/env node
// Stage 1 parity: runs the same inputs through the Node modules and `revisor-native eval`, and
// fails on any difference (value, or thrown error name and message).
//
//   node native/tests/parity/logic-parity.mjs [--bin <revisor-native>] [--repo <git checkout>]... [--commits <n>]
//
// Inputs: hand-written edge cases, every path tracked in this repository and each --repo, and the
// patches of their last --commits commits (default 40), which feed the diff scanners and
// classifyChange. Nothing is written anywhere; findings carry no matched values.
import { keyMarker, dummyWebhook } from "./synthetic-credentials.mjs";
import { execFileSync, spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import * as leakage from "../../../src/leakage.mjs";
import * as leakExclusions from "../../../src/leak-exclusions.mjs";
import * as languages from "../../../src/praesidium/languages.mjs";
import * as classification from "../../../src/change-classification.mjs";
import * as hostPolicy from "../../../src/host-policy.mjs";
import * as hostIdentifiers from "../../../src/host-identifiers.mjs";
import * as confidentialTerms from "../../../src/confidential-terms.mjs";
import * as externalVerification from "../../../src/external-verification.mjs";
import * as humanDecision from "../../../src/human-decision.mjs";
import * as reviewPlan from "../../../src/review-plan.mjs";
import * as reviewGate from "../../../src/review-gate.mjs";
import * as mergeRisk from "../../../src/merge-risk.mjs";
import * as prDisposition from "../../../src/pr-disposition.mjs";
import * as autoMerge from "../../../src/auto-merge.mjs";
import * as complexityComparison from "../../../src/complexity-comparison.mjs";
import * as riskReassessment from "../../../src/risk-reassessment.mjs";
import * as localContracts from "../../../src/local-contracts.mjs";
import * as augurBlockTimeout from "../../../src/augur-block-timeout.mjs";
import * as reviewLane from "../../../src/review-lane.mjs";
import * as repositoryWorkflow from "../../../src/repository-workflow.mjs";

import { decisionCalls } from "./decision-vectors.mjs";
import { reviewCycleCalls } from "./review-cycle-vectors.mjs";
import { contractCalls } from "./contract-vectors.mjs";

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
  "host-identifiers": hostIdentifiers,
  "confidential-terms": confidentialTerms,
  "external-verification": externalVerification,
  "human-decision": humanDecision,
  "review-plan": reviewPlan,
  "review-gate": reviewGate,
  "merge-risk": mergeRisk,
  "pr-disposition": prDisposition,
  "auto-merge": autoMerge,
  "complexity-comparison": complexityComparison,
  "risk-reassessment": riskReassessment,
  "local-contracts": localContracts,
  "augur-block-timeout": augurBlockTimeout,
  "review-lane": reviewLane,
  "repository-workflow": repositoryWorkflow,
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
    // Through JSON, as eval answers: functions (a detector's test) drop out.
    return { ok: true, value: value === undefined ? null : JSON.parse(JSON.stringify(value)) };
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
  "", "plain text", keyMarker("OPENSSH"), `ghp_${"a".repeat(24)}`, `github_pat_${"A1_".repeat(10)}`,
  `AKIA${"0".repeat(16)}`, `xASIA${"1".repeat(16)}`, `sk-proj-${"x".repeat(30)}`, `xoxb-12345-${"a".repeat(6)}`,
  dummyWebhook(16), `password: "Zx9!${"a".repeat(14)}"`,
  `api_key = "${"a".repeat(28)}"`, 'token: "your-token-is-long-enough"', 'secret="${process.env.SECRET_VALUE}"',
  "client-secret: '<placeholder-value-here>'", 'PASSWORD = "ａｂｃｄｅｆｇｈｉｊｋｌｍｎｏｐ"', 'token: "😀😀😀😀😀😀😀😀😀"',
  `a\r\nb\nghp_${"a".repeat(24)}\r\n`, `${`ghp_${"a".repeat(24)}\n`.repeat(150)}`,
];

const EDGE_HOSTS = [
  "", " ", "localhost", "LocalHost:4240", "127.0.0.1", "127.1", "0x7f.1", "[::1]", "[::1]:80", "::1", "example.com.",
  "*", "a/b", "a\\b", "a?b", "a#b", "user@host", "http://x", "dev pc", "dev-pc:4240", "bücher.de", "x".repeat(300),
  "a..b", "[fe80::1%25eth0]", "999.1.1.1",
];

const EDGE_HOST_LINES = [
  "", "10.0.0.1", "ssh admin@192.168.1.23", "192.168.1.0/24", "10.0.0.255", "100.64.0.1", "100.128.0.1",
  "172.16.5.4", "172.32.5.4", "169.254.10.10", "127.0.0.1", "8.8.8.8", "v1.10.0.1.2", "10.0.0.1.5", "a10.0.0.1",
  "10.0.0.1a", "192.168.001.010", "999.168.1.1", "x 192.168.1.2/x", "１０.0.0.1", "10.0.0.１",
  "C:\\Users\\someone\\repo", "C:\\Users\\<name>\\x", "C:\\Users", "C:/Users/%USERNAME%/x", "D:\\work\\ludiars\\Revisor\\src",
  "D:\\\\work", "path=C:/tools", "xC:\\Windows", "\"C:\\Program Files\\x\"", "/Users/someone/x", "/home/someone/.ssh/",
  "/home/<user>/x", "/home/${USER}/x", "~/home/someone/x", "/srv/home/someone/x", "a/home/someone/", "/Users/someone", "/home//x",
  "E:\\ＷＯＲＫ\\x", "C:\\Users\\Ñame\\x", "C:\\Users\\İ\\x", "/home/someone/a:b/c", "x: d:\\a d:\\b\\c e:/z",
];

const ROOTS = ["d:/work/ludiars", "/home/someone/src"];

// Invented terms only: the real dictionary never enters this repository.
const TERMS_FILES = {
  "full.json": JSON.stringify({
    keywords: [
      "Zephyrion", { id: "proj-x", value: "Nimbus Lab", category: "site-name" },
      { value: "KZM", match: "word", caseSensitive: true }, { value: "tok", match: "token" }, { value: "Wörd", match: "word" },
      { id: "dup", value: "aa-term" }, { id: "dup", value: "bb-term" }, { id: "has-zephyrion", value: "cc-term" },
      { id: "bad id", value: "dd-term" }, { id: "term:1", value: "ee-term" }, { id: " spaced ", value: "ff-term" },
      "  ", 5, null, [], { value: "ΣΟΦΙΑΣ" }, { value: "İzmir" }, { value: "  mixed CASE  " },
      { value: "dev-box-07", category: "machine-name" }, { value: "火星基地", match: "word" }, { value: "x_y", match: "token" },
    ],
    enforcement: { mode: "enforce-except", exceptRepositories: ["LUDIARS/Private", " acme/* "] },
    categories: { "private-ip": "enforce", "machine-name": { mode: "enforce" }, "site-name": "advisory", "local-path": "advisory" },
    workspaceRoots: ["/home/someone/src", "D:\\work\\ludiars"],
  }),
  "advisory.json": JSON.stringify({ keywords: ["Zephyrion", { value: "dev-box-07", category: "machine-name" }] }),
  "off.json": JSON.stringify({ keywords: ["Zephyrion"], categories: { "private-ip": "off", "local-path": "off" } }),
  "invalid.json": "{ keywords: [",
  "bom.json": "\uFEFF{\"keywords\":[\"x\"]}",
  "array.json": "[]",
  "no-keywords.json": "{}",
  "empty.json": JSON.stringify({ keywords: ["  ", 1] }),
  "category.json": JSON.stringify({ keywords: [{ value: "x", category: "planet" }] }),
  "null-category.json": JSON.stringify({ keywords: [{ value: "x", category: null }] }),
  "match.json": JSON.stringify({ keywords: [{ value: "x", match: "regex" }] }),
  "case.json": JSON.stringify({ keywords: [{ value: "x", caseSensitive: "yes" }] }),
  "enforcement.json": JSON.stringify({ keywords: ["x"], enforcement: { mode: "enforce" } }),
  "repo.json": JSON.stringify({ keywords: ["x"], enforcement: { mode: "enforce-except", exceptRepositories: ["no slash"] } }),
  "categories.json": JSON.stringify({ keywords: ["x"], categories: { "private-ip": "block" } }),
  "roots.json": JSON.stringify({ keywords: ["x"], workspaceRoots: ["/home"] }),
  "skip-bad-entry.json": JSON.stringify({ keywords: ["x", { value: "  ", category: "planet" }] }),
  "large.json": JSON.stringify({ keywords: ["x"], pad: "p".repeat(1024 * 1024) }),
};

function writeTermsFiles() {
  const dir = mkdtempSync(join(tmpdir(), "revisor-parity-"));
  for (const [name, contents] of Object.entries(TERMS_FILES)) writeFileSync(join(dir, name), contents);
  writeFileSync(join(dir, "bad-utf8.json"), Buffer.concat([Buffer.from('{"keywords":["Zeph'), Buffer.from([0xff, 0xc3]), Buffer.from('yrion"]}')]));
  mkdirSync(join(dir, "directory.json"));
  return dir;
}

const CONFIDENTIAL_TEXTS = [
  "", "Zephyrion", "the zephyrion build", "ZEPHYRION", "nimbus lab", "Nimbus  Lab", "KZM", "kzm", "AKZM", "KZM_1", "KZM-1",
  "tok", "a_tok", "tok_b", "tok-b", "1tok", "wörd", "WÖRD", "Wörds", "σοφιας", "ΣΟΦΙΑΣ", "ΣΟΦΙΑΣ.", "i̇zmir", "İZMİR", "izmir",
  "mixed case", "dev-box-07", "ssh dev-box-07.local", "火星基地", "第二火星基地", "火星基地a", "x_y", "ax_y", "x_yz", "x-y",
  "10.0.0.7 is the box", "see /home/someone/notes/", "/home/someone/src/Revisor/a.mjs", "D:\\work\\ludiars\\Revisor\\x",
  "D:\\private\\x", "Zephyrion at 192.168.1.20", "line1\r\nZephyrion\nline3", "\u0000Zephyrion",
];

const SYNTHETIC_DIFF = [
  "diff --git a/docs/Zephyrion.md b/docs/Zephyrion.md",
  "new file mode 100644",
  "--- /dev/null",
  "+++ b/docs/Zephyrion.md",
  "@@ -0,0 +1,6 @@",
  "+# Zephyrion plan",
  "+host 192.168.10.5 and /home/someone/notes/x",
  "+path /home/someone/src/Revisor/a.mjs only",
  "++++ an added line that starts with ++",
  "+Nimbus Lab on dev-box-07",
  "\\ No newline at end of file",
  "diff --git a/tests/fixtures/ip.txt b/tests/fixtures/ip.txt",
  "+++ b/tests/fixtures/ip.txt",
  "@@ -1,3 +1,4 @@",
  " context",
  "-removed 10.0.0.9",
  "+added 10.0.0.9",
  "+KZM and tok_x",
  "diff --git \"a/\\346\\227\\245.txt\" \"b/\\346\\227\\245.txt\"",
  "+++ \"b/\\346\\227\\245.txt\"",
  "@@ -1 +1 @@",
  "+zephyrion again",
  "diff --git a/x b/x",
  "+++ \"b/broken",
  "@@ -5 +7,2 @@",
  "+Zephyrion with an unparsed path",
  "diff --git a/ctrl b/ctrl",
  "+++ b/ctrl\tname",
  "@@ -1 +1 @@",
  "+Zephyrion in a control path",
  "",
].join("\n");

function confidentialCalls(dir, patches) {
  const calls = [];
  const file = (name) => join(dir, name);
  const names = [...Object.keys(TERMS_FILES), "bad-utf8.json", "directory.json", "missing.json"];
  for (const name of names) {
    calls.push({ fn: "confidential-terms.loadConfidentialPolicy", args: [file(name)] });
    calls.push({ fn: "confidential-terms.loadConfidentialTerms", args: [file(name)] });
  }
  for (const path of ["", "relative/terms.json", "//server/share/x.json", "\\\\server\\x.json", null]) {
    calls.push({ fn: "confidential-terms.loadConfidentialPolicy", args: [path] });
  }
  for (const env of [{}, { REVISOR_CONFIDENTIAL_TERMS_FILE: "  /x/y.json  " }, { REVISOR_CONFIDENTIAL_TERMS_FILE: "   " }, { REVISOR_CONFIDENTIAL_TERMS_FILE: 3 }]) {
    calls.push({ fn: "confidential-terms.confidentialTermsPath", args: [env] });
  }
  const policy = confidentialTerms.loadConfidentialPolicy(file("full.json"));
  const terms = policy.terms;
  for (const text of CONFIDENTIAL_TEXTS) {
    for (const term of terms) calls.push({ fn: "confidential-terms.confidentialTermMatches", args: [text, term] });
  }
  const detectors = hostIdentifiers.enabledBuiltinDetectors(policy.categories);
  const exclusions = { workspaceRoots: policy.workspaceRoots };
  // Small patches only: each call carries its diff, and the large ones are covered by the leak scans.
  const diffs = [SYNTHETIC_DIFF, ...patches.map(({ diff }) => diff).filter((diff) => diff.length < 200_000).slice(0, 6)];
  for (const diff of diffs) {
    calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [diff, terms, { changedPaths: ["Zephyrion/a.txt", "", 4], detectors, exclusions }] });
    calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [diff, terms, {}] });
    calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [diff, [], { detectors }] });
    for (const name of ["full.json", "advisory.json", "off.json", "invalid.json"]) {
      const env = { REVISOR_CONFIDENTIAL_TERMS_FILE: file(name) };
      calls.push({ fn: "confidential-terms.configuredConfidentialTermsAdvisory", args: [{ unifiedDiff: diff, changedPaths: ["docs/Zephyrion.md"], env }] });
      for (const repository of ["ludiars/revisor", " LUDIARS/Private ", "acme/tool", null, ""]) {
        calls.push({ fn: "confidential-terms.configuredConfidentialTermsOutcome", args: [{ unifiedDiff: diff, changedPaths: [], pullRequest: { title: "Add Zephyrion", body: "on dev-box-07\nat 10.0.0.7\nsee /home/someone/src/Revisor" }, repository, env }] });
      }
    }
  }
  const many = ["--- a/m", "+++ b/m", "@@ -1 +1,150 @@", ...Array.from({ length: 150 }, (_, i) => `+Zephyrion ${i} 10.0.0.${(i % 200) + 1}`)].join("\n");
  calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [many, terms, { detectors, exclusions }] });
  for (const repository of ["ludiars/revisor", "acme/x"]) {
    calls.push({ fn: "confidential-terms.configuredConfidentialTermsOutcome", args: [{ unifiedDiff: many, repository, env: { REVISOR_CONFIDENTIAL_TERMS_FILE: file("full.json") } }] });
  }
  calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [null, terms, {}] });
  calls.push({ fn: "confidential-terms.scanAddedDiffForConfidentialTerms", args: [null, [], {}] });
  calls.push({ fn: "confidential-terms.configuredConfidentialTermsOutcome", args: [{ unifiedDiff: 5, env: { REVISOR_CONFIDENTIAL_TERMS_FILE: file("full.json") } }] });
  calls.push({ fn: "confidential-terms.configuredConfidentialTermsOutcome", args: [{ unifiedDiff: "", env: {} }] });
  calls.push({ fn: "confidential-terms.configuredConfidentialTermsAdvisory", args: [{ unifiedDiff: "", env: {} }] });
  for (const text of [...CONFIDENTIAL_TEXTS, null, 3]) {
    calls.push({ fn: "confidential-terms.scanTextForConfidentialTerms", args: [text, terms, "[pr-body]", detectors, exclusions] });
    calls.push({ fn: "confidential-terms.scanTextForConfidentialTerms", args: [text, terms, "tests/x", detectors, null] });
  }
  for (const repository of ["ludiars/revisor", "LUDIARS/Private", "acme/a", "acmex/a", "", null, 7]) {
    calls.push({ fn: "confidential-terms.isConfidentialTermsEnforced", args: [policy, repository] });
    for (const kind of [null, "private-ip", "local-path", "machine-name", "site-name"]) {
      calls.push({ fn: "confidential-terms.isConfidentialKindEnforced", args: [policy, repository, kind] });
    }
    for (const [title, body] of [["Add Zephyrion", "fine"], ["fine", "on dev-box-07"], ["ip", "10.0.0.7"], ["ok", "/home/someone/src/Revisor"], ["clean", null]]) {
      calls.push({ fn: "confidential-terms.assertCommitMessageFreeOfConfidentialTerms", args: [{ repository, title, body, env: { REVISOR_CONFIDENTIAL_TERMS_FILE: file("full.json") } }] });
    }
  }
  calls.push({ fn: "confidential-terms.isConfidentialTermsEnforced", args: [null, "x/y"] });
  calls.push({ fn: "confidential-terms.assertCommitMessageFreeOfConfidentialTerms", args: [{ title: "Zephyrion", env: { REVISOR_CONFIDENTIAL_TERMS_FILE: file("invalid.json") } }] });
  calls.push({ fn: "confidential-terms.assertCommitMessageFreeOfConfidentialTerms", args: [{ title: "Zephyrion", env: {} }] });
  for (const result of [
    null, { scanned: false }, { scanned: true, totalFindings: 0, findings: [] },
    { scanned: true, totalFindings: 3, totalFiles: 9, findings: [{ path: "a" }, { path: "b", kind: "private-ip" }, { path: "a", kind: "local-path" }] },
    { scanned: true, totalFindings: 7, findings: Array.from({ length: 7 }, (_, i) => ({ path: `p${i}` })) },
    { scanned: true, totalFindings: 2, totalFiles: 1.5, findings: [{ path: "x", kind: "site-name" }, { path: "x", kind: "machine-name" }] },
  ]) calls.push({ fn: "confidential-terms.confidentialTermsAdvisory", args: [result] });
  return calls;
}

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
  const classifications = [];
  for (const { diff, paths: changed } of patches) {
    classifications.push(JSON.parse(JSON.stringify(classification.classifyChange({ changedPaths: changed, unifiedDiff: diff }))));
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
    calls.push({ fn: "host-policy.isCrossSiteRequest", args: [{ host, origin: `http://${host}` }] });
    calls.push({ fn: "host-policy.isCrossSiteRequest", args: [{ host: "127.0.0.1:4240", origin: host }] });
  }
  for (const site of [undefined, "", "none", "same-origin", "same-site", "cross-site", "None", "none, none"]) {
    for (const origin of [undefined, "", "null", "http://127.0.0.1:4240", "HTTP://127.0.0.1:4240/a", "http://127.0.0.1", "https://example.com", "http://[::1]:4240"]) {
      for (const host of ["127.0.0.1:4240", "127.0.0.1", "[::1]:4240", undefined]) {
        calls.push({ fn: "host-policy.isCrossSiteRequest", args: [{ host, origin, "sec-fetch-site": site }] });
      }
    }
  }
  const hostLines = new Set(EDGE_HOST_LINES);
  for (const { diff } of patches) {
    for (const line of diff.split("\n")) if (line.startsWith("+") && !line.startsWith("+++")) hostLines.add(line.slice(1));
  }
  for (const line of hostLines) {
    calls.push({ fn: "host-identifiers.containsPrivateIp", args: [line] });
    calls.push({ fn: "host-identifiers.containsLocalPath", args: [line] });
    calls.push({ fn: "host-identifiers.localPathsAllUnderRoots", args: [line, ROOTS] });
    calls.push({ fn: "leak-exclusions.isExcludedHostFinding", args: [{ kind: "local-path", path: "docs/a.md", lineText: line }, { workspaceRoots: ROOTS }] });
  }
  for (const line of EDGE_HOST_LINES) {
    calls.push({ fn: "host-identifiers.localPathsAllUnderRoots", args: [line, ["c:/users/someone", "e:/ｗｏｒｋ", "c:/users/ñame", "c:/users/i̇"]] });
  }
  for (const finding of [
    { kind: "private-ip", path: "tests/a.txt" }, { kind: "site-name", path: "report/x.json" }, { kind: "secret", path: "tests/x" },
    { kind: "local-path", path: "a.md", lineText: 5 }, { kind: "local-path", path: "a.md", lineText: null }, { kind: "local-path", path: 3 },
    {}, null, "x", { kind: "machine-name", path: "a\\__tests__\\b" },
  ]) {
    calls.push({ fn: "leak-exclusions.isExcludedHostFinding", args: [finding, { workspaceRoots: ROOTS }] });
    calls.push({ fn: "leak-exclusions.isExcludedHostFinding", args: [finding] });
  }
  for (const raw of [
    [], ["d:/work/x"], ["D:\\Work\\X\\"], ["  /home/someone/src  "], ["c:/"], ["c:/x"], ["/home"], ["/home/x"], ["/home//x"],
    [5], [""], "d:/x", null, {}, ["\u3000/home/someone/x\u3000"], ["/HOME/KAZ"], ["ｃ:/x/y"],
  ]) calls.push({ fn: "host-identifiers.normalizeWorkspaceRoots", args: [raw] });
  calls.push({ fn: "host-identifiers.normalizeWorkspaceRoots", args: [] });
  for (const raw of [
    {}, { "private-ip": "off" }, { "local-path": { mode: "enforce" } }, { "site-name": "bad" }, { "unknown": "off" },
    { "machine-name": { mode: 3 } }, { "1": "off", "site-name": "bad" }, { "site-name": "bad", "1": "off" },
    { toString: "off" }, { "private-ip": null }, [], null, "x", { "local-path": ["off"] },
  ]) {
    calls.push({ fn: "host-identifiers.normalizeCategoryModes", args: [raw] });
    if (raw && typeof raw === "object") calls.push({ fn: "host-identifiers.enabledBuiltinDetectors", args: [raw] });
  }
  calls.push({ fn: "host-identifiers.normalizeCategoryModes", args: [] });
  calls.push({ fn: "host-identifiers.enabledBuiltinDetectors", args: [] });
  calls.push(...confidentialCalls(options.termsDir, patches));
  calls.push(...decisionCalls(MODULES, classifications));
  calls.push(...reviewCycleCalls());
  calls.push(...contractCalls());
  calls.push({ fn: "host-policy.normalizeAllowedHosts", args: [Array.from({ length: 65 }, (_, i) => `h${i}`)] });
  calls.push({ fn: "host-policy.normalizeAllowedHosts", args: ["x"] });
  return calls;
}

function main() {
  const options = parseArgs(process.argv.slice(2));
  options.termsDir = writeTermsFiles();
  // gateOutcome is wrapped by Augur's contract runtime, which appends a verdict line per call
  // under VESTIGIUM_LOGS_DIR; keep those lines in the scratch directory, not in the checkout.
  process.env.VESTIGIUM_LOGS_DIR = join(options.termsDir, "logs");
  try {
    run(options);
  } finally {
    rmSync(options.termsDir, { recursive: true, force: true });
  }
}

function run(options) {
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
