// Parity inputs for the local API's request validation (local-contracts.mjs) and the small
// validators it uses. Made-up bodies from a seeded generator plus hand-written edge cases; the
// repository names, paths and links are invented.

import { generator } from "./decision-vectors.mjs";

const REPOSITORIES = ["LUDIARS/Sample", "org/repo.name", "a_b/c-d", "bad", "/x", "org/", "org/re po", "org/repo/extra", " org/repo ", ""];
const ROOTS = ["/srv/repos/sample", "relative/path", "/srv/with\ttab", "/", "C:\\repos\\sample", "  /srv/padded  ", ""];
const REFS = ["main", "feature/x", "release-1.2", "/lead", "trail/", "a..b", "a//b", "a@{b", "日本", "v1.0", "  main  ", "", "a b"];
const COMMANDS = ["node", "npm", "cargo test", "echo \"x\"", "a&b", "run|tee", "x>y", "ok^", "100%", "hey!", "C:\\tools\\run.exe"];
const ARGS = ["--test", "spec/x.test.mjs", "", "a\nb", "a\rb", "a&b", "--flag=%PATH%", "日本語", "x".repeat(1001), "x".repeat(1000)];
const CWDS = [".", "packages/a", "./a/../b", "..", "../x", "a/../..", "a/../../b", "..foo", "./..foo/x", "/abs", "a//b", "C:\\x", "a\\..\\..", "", "  sub  "];
const KINDS = ["code", "docs", "test", "config", "infra", "asset", "generated", "other", 5];
const TITLES = ["審査の改善", "Fix the parser", "修正", "  バグ修正  ", "", "ｶﾀｶﾅ", "漢字".repeat(130), "ア".repeat(256), "ア".repeat(257), "x 一"];
const TARGETS = ["discord:dev", "slack:ops-room", "concordia", "discord:", "slack:a b", "email:x", "concordia ", "  discord:dev  ", "", "x".repeat(101)];
const LINKS = [
  "https://discord.com/channels/123/456/789",
  "https://discord.com/channels/@me/456/789",
  "https://DISCORD.com/channels/1/2/3",
  "https://discord.com/channels/1/2/3?x=1",
  "https://discord.com/channels/1/2/3?token=abc",
  "https://discord.com/channels/1/2/3?Access_Token=abc",
  "https://discord.com/channels/1/2/3?sig",
  "https://discord.com/channels/1/2/3#frag",
  "https://discord.com/channels/1/2/3#",
  "https://user:pw@discord.com/channels/1/2/3",
  "https://user@discord.com/channels/1/2/3",
  "http://discord.com/channels/1/2/3",
  "https://discord.com/channels/1/2",
  "https://discord.com/channels/x/2/3",
  "https://discord.com:443/channels/1/2/3",
  "https://discord.com:8443/channels/1/2/3",
  "https://discord.com/channels/1/2/3/",
  "https://discord.com/./channels/1/2/3",
  "https://disc%6Frd.com/channels/1/2/3",
  "https://team.slack.com/archives/C0123ABC/p1700000000123456",
  "https://team.slack.com/archives/c0123/p1",
  "https://slack.com/archives/C1/p1",
  "https://evil.com/.slack.com/archives/C1/p1",
  "https://a.slack.com/archives/C1/p1?key=1",
  "https://a.slack.com/archives/C1/p",
  "https://a.slack.com/archives/C1/x1",
  "https://a.slack.com/archives/C1/p1?api%5Fkey=1",
  "https://a.slack.com/archives/C1/p1?a=1&password=2",
  "https://a.slack.com/archives/C1/p1?TOKEN=x",
  "https://a.slack.com/archives/C1/p1?token2=x",
  "https://a.slack.com/archives/C1/p1?to+ken=x",
  "  https://discord.com/channels/1/2/3  ",
  "https://discord.com/chan\tnels/1/2/3",
  "not a url",
  "",
  "https://[::1]/channels/1/2/3",
  "https://discord.com/channels/1/2/3?%74oken=1",
];

function testCaseOf(g) {
  const value = {};
  put(g, value, "name", `case-${g.int(20)}`, 0.01);
  if (g.chance(0.02)) value.name = g.pick(["", "  ", 5, "x".repeat(101), " 重複 "]);
  put(g, value, "command", g.chance(0.93) ? g.pick(COMMANDS.slice(0, 3)) : g.pick(COMMANDS), 0.03);
  if (g.chance(0.3)) value.args = g.chance(0.9) ? g.some(ARGS.slice(0, 3), 4) : g.pick([null, "x", g.some(ARGS, 3), Array(65).fill("a")]);
  if (g.chance(0.4)) value.cwd = g.chance(0.6) ? g.pick(CWDS.slice(0, 3)) : g.pick(CWDS);
  if (g.chance(0.3)) value.timeout_ms = g.chance(0.6) ? 60000 : g.pick([60000, 999, 1000, 3600000, 3600001, "120000", 1500.5, null, [], [5000], "1e4", "0x3e8", true]);
  if (g.chance(0.3)) value.kinds = g.chance(0.6) ? [g.pick(KINDS.slice(0, 7)), ...g.some(KINDS.slice(0, 7), 2)] : g.pick([null, [], g.some(KINDS.slice(0, 7), 4), g.some(KINDS, 3), "code", Array(8).fill("code")]);
  if (g.chance(0.2)) value.runtime = g.pick([true, false, true, false, "yes", null]);
  if (g.chance(0.2)) value.always = g.pick([true, false, true, false, 1]);
  if (g.chance(0.2)) value.database = g.pick([true, false, true, false, "true", null]);
  return g.chance(0.02) ? g.pick([null, "x", [value]]) : value;
}

function registrationOf(g) {
  const body = {};
  put(g, body, "repository", g.chance(0.85) ? "LUDIARS/Sample" : g.pick(REPOSITORIES), 0.02);
  put(g, body, "root_path", g.chance(0.85) ? "/srv/repos/sample" : g.pick(ROOTS), 0.02);
  if (g.chance(0.4)) body.base_ref = g.chance(0.7) ? "main" : g.pick(REFS);
  body.test_cases = g.chance(0.95) ? Array.from({ length: g.int(3) + 1 }, () => testCaseOf(g)) : g.pick([[], null, "x", Array(33).fill({ name: "a", command: "b" })]);
  if (g.chance(0.3)) body.workflow = g.pick(["revisor", "github", "revisor", "github", null, "gitlab", 1]);
  if (g.chance(0.3)) body.notify = notifyOf(g);
  if (g.chance(0.3)) body.augur_block_timeout_ms = g.chance(0.6) ? 1800000 : g.pick([1, 0, 1800000, 14400000, 14400001, 2.5, "60000", null]);
  return g.chance(0.02) ? g.pick([null, "x", [], 0]) : body;
}

function notifyOf(g) {
  if (g.chance(0.1)) return g.pick([null, "x", [], {}]);
  const value = {};
  for (const key of ["release", "merged", "pushed", "1"]) {
    if (!g.chance(key === "pushed" || key === "1" ? 0.05 : 0.6)) continue;
    value[key] = g.chance(0.9) ? g.some(TARGETS.slice(0, 3), 3) : g.pick([null, "x", g.some(TARGETS, 3), Array(51).fill("concordia")]);
  }
  return value;
}

function prBodyOf(g) {
  const lines = [];
  const section = (heading) => {
    lines.push(g.chance(0.9) ? `## ${heading}` : g.pick([`##  ${heading}  `, `##${heading}`, `### ${heading}`, `## ${heading}\u3000`, `##\t${heading}`]));
    for (let i = g.int(3) + (g.chance(0.8) ? 1 : 0); i > 0; i -= 1) lines.push(g.chance(0.75) ? g.pick(["- 実装しました", "- 確認できること"]) : g.pick(["- 実装しました", "- 確認できること", "English only", "### 小見出し", "", "  - 確認する  ", "# 見出し", "#### x"]));
  };
  if (g.chance(0.96)) section("実装内容");
  if (g.chance(0.96)) section("受け入れ条件");
  if (g.chance(0.15)) lines.splice(g.int(lines.length), 0, g.pick(["## その他", "text", "##\tその他"]));
  return lines.join(g.pick(["\n", "\r\n", "\n\n"]));
}

function submissionOf(g) {
  const body = {};
  put(g, body, "repository", g.chance(0.92) ? "LUDIARS/Sample" : g.pick(REPOSITORIES), 0.02);
  put(g, body, "title", g.chance(0.8) ? "審査の改善" : g.pick(TITLES), 0.02);
  put(g, body, "body", prBodyOf(g), 0.02);
  if (g.chance(0.4)) {
    body.source_links = g.chance(0.9)
      ? Array.from({ length: g.int(3) }, () => ({ platform: g.pick(["discord", "slack", "slack", "teams", " discord "]), label: g.pick(["会話", "thread", "", "x".repeat(101)]), url: g.pick(LINKS) }))
      : g.pick([null, "x", Array(9).fill(null), [null]]);
    for (const link of Array.isArray(body.source_links) ? body.source_links : []) {
      if (link && link.platform === "discord" && link.url.includes("slack.com") && g.chance(0.7)) link.platform = "slack";
      if (link && link.platform === "slack" && link.url.includes("discord.com") && g.chance(0.7)) link.platform = "discord";
    }
  }
  if (g.chance(0.3)) body.author = g.pick(["someone", "", null, 5, "x".repeat(101)]);
  for (const key of ["labels", "assignees", "reviewers"]) if (g.chance(0.2)) body[key] = g.pick([["a", " a ", "b"], [], ["", "x"], "x", [5], null]);
  put(g, body, "head_ref", g.chance(0.8) ? "feature/x" : g.pick(REFS), 0.03);
  if (g.chance(0.3)) body.base_ref = g.pick(REFS);
  if (g.chance(0.3)) body.fast_lane = g.chance(0.8) ? g.pick([true, false]) : g.pick(["true", null, 1]);
  if (g.chance(0.3)) body.session_id = g.chance(0.8) ? g.pick(["session-1", "", "  ", null, " s "]) : g.pick([5, "x".repeat(129)]);
  if (g.chance(0.1)) body.draft = true;
  return g.chance(0.02) ? g.pick([null, [], "x"]) : body;
}

const SHAS = ["a".repeat(40), "ABCDEF0123456789abcdef0123456789ABCDEF01", "g".repeat(40), "a".repeat(39), "a".repeat(41), 5];
const TIMES = [
  "2026-12-14T10:00:00Z", "2026-12-14T10:00:00.123+09:00", "2026-12-14T10:00+0900", "2026-02-30T00:00Z",
  "2026-13-01T00:00Z", "2026-12-14T24:00", "2026-12-14T24:00:01", "2026-12-14T23:60", "2026-12-14T10",
  "2026-12-14T10:00:00 GMT", "2026-12-14t10:00", "2026-12-14 10:00", "2026-12-14T10:00:00z", "2026-12-14T10:00:00.Z",
  "2026-12-14T10:00:00+24:00", "2026-12-14T10:00:00-23:59", "2026-12-14T", "2026-12-14T10:00:00.0001Z",
  "2026-12-14T24:00:00.000", "2026-12-14T24:00:00.001", "2026-12-14T10:00:00ZZ", "2026-12-14T1:00", "12026-12-14T10:00Z", 5,
];

function verificationOf(g) {
  const body = {};
  put(g, body, "source", g.chance(0.97) ? "augur" : g.pick(["other", 5]), 0.01);
  put(g, body, "headSha", g.chance(0.9) ? g.pick(SHAS.slice(0, 2)) : g.pick(SHAS), 0.01);
  put(g, body, "decision", g.chance(0.97) ? "accept" : g.pick(["reject", null]), 0.01);
  put(g, body, "at", g.chance(0.88) ? g.pick(TIMES.slice(0, 3)) : g.pick(TIMES), 0.01);
  const counts = (keys) => {
    const value = {};
    for (const key of keys) put(g, value, key, g.chance(0.98) ? g.int(30) : g.pick([-1, 1.5, "3", null]), 0.003);
    return value;
  };
  put(g, body, "summary", counts(["total", "passed", "failed", "skipped", "error"]), 0.01);
  if (body.summary && g.chance(0.3)) body.summary.contracts = g.chance(0.9) ? counts(["covered", "violated", "uncovered"]) : g.pick([null, "x"]);
  put(g, body, "runId", g.chance(0.9) ? "run-1" : g.pick(["", "x".repeat(256), "x".repeat(255), 5]), 0.01);
  put(g, body, "by", g.chance(0.9) ? g.pick(["augur", "  ci  "]) : "", 0.01);
  put(g, body, "bundle", { kind: g.chance(0.9) ? "contract" : g.pick(["", 5]), testIds: g.chance(0.9) ? g.some(["t1", " t2 ", "t3"], 3) : g.pick([null, "x", [""], [5]]) }, 0.03);
  if (g.chance(0.95)) body.reportUrl = g.chance(0.9) ? g.pick(["https://example.invalid/report", null]) : g.pick([5, ""]);
  if (g.chance(0.95)) body.note = g.chance(0.9) ? g.pick(["note", null, "x".repeat(2000)]) : g.pick(["x".repeat(2001), 5]);
  return g.chance(0.02) ? g.pick([null, "x", []]) : body;
}

// Sets `key` to `value` nearly always; otherwise leaves it out or writes null.
function put(g, target, key, value, missing = 0.02) {
  if (g.chance(missing)) {
    if (g.chance(0.5)) target[key] = null;
    return target;
  }
  target[key] = value;
  return target;
}

export function contractCalls({ seed = 20261216, count = 1500 } = {}) {
  const calls = [];
  const g = generator(seed);
  const push = (fn, args) => {
    const wire = [...args];
    while (wire.length > 0 && wire.at(-1) === undefined) wire.pop();
    calls.push({ fn, args: wire.map((arg) => (arg === undefined ? null : JSON.parse(JSON.stringify(arg)))) });
  };
  for (let index = 0; index < count; index += 1) {
    push("local-contracts.validateRepositoryRegistration", [registrationOf(g)]);
    push("local-contracts.validatePullRequestSubmission", [submissionOf(g)]);
    push("local-contracts.validateExternalVerification", [verificationOf(g)]);
    push("local-contracts.repositoryNotify", [notifyOf(g)]);
  }
  const sessions = [undefined, null, {}, { session_id: "s" }, { session_id: "  " }, { session_id: 3 }, [], "x", 0, false];
  for (const body of sessions) {
    push("local-contracts.validateFastLanePromotion", [body]);
    push("local-contracts.validateReviewRetry", [body]);
  }
  for (const fastLane of [true, false, null, "true", 0]) push("local-contracts.validateReviewRetry", [{ fast_lane: fastLane }]);
  for (const value of [undefined, 1, 0, 14400000, 14400001, 3.5, "5", null, true]) push("augur-block-timeout.validateAugurBlockTimeout", [value]);
  for (const args of [[undefined], [true], [false], [null], [1, "fast"], ["x", "flag"]]) push("review-lane.reviewLaneFromOptIn", args);
  for (const args of [["revisor"], ["github", "w"], ["gitlab"], [null, "label"], [undefined]]) push("repository-workflow.assertRepositoryWorkflow", args);
  // Every link alone, so each reaches the URL checks.
  for (const url of LINKS) {
    for (const platform of ["discord", "slack"]) {
      push("local-contracts.validatePullRequestSubmission", [{
        repository: "LUDIARS/Sample", title: "修正", body: "## 実装内容\n- 直した\n## 受け入れ条件\n- 通る",
        head_ref: "feature/x", source_links: [{ platform, label: "会話", url }, { platform, label: "重複", url }],
      }]);
    }
  }
  for (const at of TIMES) {
    push("local-contracts.validateExternalVerification", [{
      source: "augur", headSha: SHAS[1], decision: "accept", at,
      summary: { total: 1, passed: 1, failed: 0, skipped: 0, error: 0 }, runId: "r", by: "b",
      bundle: { kind: "k", testIds: [] }, reportUrl: null, note: null,
    }]);
  }
  for (const cwd of CWDS) {
    push("local-contracts.validateRepositoryRegistration", [{
      repository: "LUDIARS/Sample", root_path: "/srv/repos/sample", test_cases: [{ name: "a", command: "node", cwd }],
    }]);
  }
  push("local-contracts.validateRepositoryRegistration", [{
    repository: "LUDIARS/Sample", root_path: "/srv/repos/sample",
    test_cases: [{ name: "a", command: "node" }, { name: " a ", command: "npm" }],
  }]);
  for (const reviewCheckout of ["full", "sparse", null, undefined, "Sparse", "", 1, ["sparse"]]) {
    push("local-contracts.validateRepositoryRegistration", [{
      repository: "LUDIARS/Sample", root_path: "/srv/repos/sample", test_cases: [{ name: "a", command: "node" }],
      notify: { merged: ["concordia"] }, review_checkout: reviewCheckout,
    }]);
  }
  push("local-contracts.repositoryNotify", [{ merged: ["concordia"], 2: ["x"], 1: ["y"] }]);
  push("local-contracts.repositoryNotify", [{ merged: ["concordia", "concordia"], release: [] }]);
  return calls;
}
