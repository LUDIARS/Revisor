#!/usr/bin/env node
// Stage 6: the service quiz in C++ (`revisor-native quiz`) against src/quiz-*.mjs. The pure
// functions are compared on vectors, the material on real git checkouts, and the service on a
// temporary store each side owns, with the same fixed clock, the same scripted auxiliary model and
// the same records: every answer, every stored record and every prompt must match.
//
//   node native/tests/parity/quiz-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "./lines.mjs";
import { fileURLToPath, pathToFileURL } from "node:url";
import { isDeepStrictEqual } from "node:util";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}

const model = await load("src/quiz-model.mjs");
const selection = await load("src/quiz-selection.mjs");
const material = await load("src/quiz-material.mjs");
const prompt = await load("src/quiz-prompt.mjs");
const { QuizStore, resolveQuizDbPath } = await load("src/quiz-store.mjs");
const { QuizService, QuizRequestError } = await load("src/quiz-service.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);

let failures = 0;
let compared = 0;
function check(label, condition, detail) {
  compared += 1;
  if (condition) return;
  failures += 1;
  console.error(`DIFF ${label}${detail === undefined ? "" : `: ${JSON.stringify(detail)}`}`);
}
function same(label, node, native) {
  check(label, isDeepStrictEqual(node, native), { node, native });
}

// ---- the native side ----

const child = spawn(bin, ["quiz"], { stdio: ["pipe", "pipe", "inherit"] });
const lines = createInterface({ input: child.stdout });
const waiting = [];
lines.on("line", (line) => waiting.shift()?.(JSON.parse(line)));
function nativeCall(call, ...callArgs) {
  return new Promise((resolveAnswer) => {
    waiting.push(resolveAnswer);
    child.stdin.write(`${JSON.stringify({ call, args: callArgs })}\n`);
  });
}
/** The native answer as Node would give it: the value, or { error } for a throw. */
async function nativeValue(call, ...callArgs) {
  const answer = await nativeCall(call, ...callArgs);
  if (answer.error) return { error: answer.error };
  return answer.value;
}
/** The Node answer in the same shape. */
async function nodeValue(work) {
  try {
    return JSON.parse(JSON.stringify(await work() ?? null));
  } catch (error) {
    if (error instanceof QuizRequestError) {
      return { error: { name: "QuizRequestError", status: error.status, message: error.message } };
    }
    return { error: { name: error.name, message: error.message } };
  }
}

// ---- fixtures ----

function question(index, category = index < 5 ? "design" : "implementation", evidence = ["spec/architecture.md"]) {
  return {
    category,
    prompt: `問題 ${index + 1}: この構成で状態を持つのはどこか`,
    choices: [`選択肢A${index}`, `選択肢B${index}`, `選択肢C${index}`, `選択肢D${index}`],
    answer: index % 4,
    explanation: `題材にそう書かれているため (${index + 1})`,
    evidence,
  };
}
const questions = (evidence) => Array.from({ length: 10 }, (_, index) => question(index, undefined, evidence));
const replaced = (index, change) => questions().map((entry, at) => (at === index ? change(entry) : entry));

const work = mkdtempSync(join(tmpdir(), "revisor-quiz-parity-"));
const git = (cwd, ...gitArgs) => {
  const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
  if (result.status !== 0) throw new Error(`git ${gitArgs.join(" ")}: ${result.stderr}`);
  return result.stdout.trim();
};
function fixtureRepository(name, files) {
  const root = join(work, name);
  mkdirSync(root, { recursive: true });
  git(root, "init", "-q", "-b", "main");
  git(root, "config", "user.name", "Example Author");
  git(root, "config", "user.email", "author@example.invalid");
  git(root, "config", "commit.gpgsign", "false");
  for (const [path, content] of Object.entries(files)) {
    mkdirSync(dirname(join(root, path)), { recursive: true });
    writeFileSync(join(root, path), content);
  }
  git(root, "add", "-A");
  git(root, "commit", "-q", "-m", "docs");
  return root;
}

const featureFiles = Object.fromEntries(Array.from({ length: 9 }, (_, index) =>
  [`spec/feature/f${index}.md`, `機能 ${index} の説明\n`]));
const alphaRoot = fixtureRepository("alpha", {
  "README.md": "# Alpha\n境界の説明\n",
  "spec/architecture.md": "構成: サーバとワーカー\n",
  ...featureFiles,
  "spec/feature/nested/ignored.md": "対象外\n",
  "spec/domains/b.domain.json": "{\"name\":\"b\"}\n",
  "spec/domains/a.domain.json": "{\"name\":\"a\"}\n",
  "spec/other.md": "対象外\n",
});
const emptyRoot = fixtureRepository("empty", { "src/index.mjs": "export {};\n" });
const betaRoot = fixtureRepository("beta", { "spec/architecture.md": "Beta の構成\n" });
writeFileSync(join(betaRoot, "spec/architecture.md"), "Beta の構成 (改)\n");
writeFileSync(join(betaRoot, "src.mjs"), "export const x = 1;\n");
git(betaRoot, "add", "-A");
git(betaRoot, "commit", "-q", "-m", "change");
const betaSha = git(betaRoot, "rev-parse", "HEAD");

const REPOSITORIES = [
  { repository: "LUDIARS/Beta", rootPath: betaRoot, baseRef: "main" },
  { repository: "LUDIARS/Alpha", rootPath: alphaRoot, baseRef: "main" },
  { repository: "LUDIARS/Empty", rootPath: emptyRoot, baseRef: "main" },
  { repository: "LUDIARS/Gone", rootPath: join(work, "missing"), baseRef: "main" },
];

// ---- pure functions ----

const validateVectors = [
  [questions(), {}],
  [questions(), { allowedEvidence: ["spec/architecture.md"] }],
  [questions(["./spec\\architecture.md "]), { allowedEvidence: ["spec/architecture.md"] }],
  [questions(), { allowedEvidence: ["README.md"] }],
  ["not an array", {}],
  [questions().slice(0, 9), {}],
  [replaced(2, () => null), {}],
  [replaced(2, () => [1, 2]), {}],
  [replaced(3, (entry) => ({ ...entry, category: "other" })), {}],
  [replaced(3, (entry) => ({ ...entry, prompt: "English only" })), {}],
  [replaced(3, (entry) => ({ ...entry, prompt: "あ".repeat(401) })), {}],
  [replaced(3, (entry) => ({ ...entry, prompt: `\u0001  問題\u0007 ` })), {}],
  [replaced(4, (entry) => ({ ...entry, choices: ["a", "b", "c"] })), {}],
  [replaced(4, (entry) => ({ ...entry, choices: ["a", "b", "c", " "] })), {}],
  [replaced(4, (entry) => ({ ...entry, choices: ["a", "b", "c", "a "] })), {}],
  [replaced(4, (entry) => ({ ...entry, choices: ["a", "b", "c", 4] })), {}],
  [replaced(5, (entry) => ({ ...entry, answer: 4 })), {}],
  [replaced(5, (entry) => ({ ...entry, answer: 1.5 })), {}],
  [replaced(5, (entry) => ({ ...entry, answer: "1" })), {}],
  [replaced(5, (entry) => ({ ...entry, answer: 2.0 })), {}],
  [replaced(6, (entry) => ({ ...entry, explanation: "" })), {}],
  [replaced(6, (entry) => ({ ...entry, evidence: [] })), {}],
  [replaced(6, (entry) => ({ ...entry, evidence: ["a", "b", "c", "d"] })), {}],
  [replaced(6, (entry) => ({ ...entry, evidence: ["  "] })), {}],
  [replaced(6, (entry) => ({ ...entry, evidence: [7] })), {}],
  [questions().map((entry) => ({ ...entry, category: "design" })), {}],
  [questions().map((entry, index) => ({ ...entry, category: index < 7 ? "design" : "implementation" })), {}],
  [questions().map((entry) => ({ ...entry, prompt: "𠮷".repeat(200) })), {}],
  [questions().map((entry) => ({ ...entry, prompt: "𠮷".repeat(201) })), {}],
];
for (const [index, [raw, options]] of validateVectors.entries()) {
  same(`validateQuestions #${index}`, await nodeValue(() => model.validateQuestions(raw, options)),
    await nativeValue("validateQuestions", raw, options));
}

const ready = {
  id: "daily-2026-12-10",
  kind: "daily",
  status: "ready",
  title: "デイリークイズ 2026-12-10",
  repository: "LUDIARS/Revisor",
  date: "2026-12-10",
  createdAt: "2026-12-10T00:00:00.000Z",
  questions: questions(),
};
const publicVectors = [
  ready,
  { ...ready, status: "generating" },
  { ...ready, status: "failed", failure: { code: "x", detail: null } },
  { ...ready, status: "failed" },
  { ...ready, status: "pending", failure: { code: "kept out" } },
  { id: "merge-1", kind: "merge", status: "ready", pullRequest: { id: 1 }, readyAt: "r", questions: questions() },
  { id: "x", status: "pending", title: null },
];
for (const [index, quiz] of publicVectors.entries()) {
  same(`publicQuiz #${index}`, await nodeValue(() => model.publicQuiz(quiz)), await nativeValue("publicQuiz", quiz));
}

const attemptVectors = [
  { respondent: "dev", answers: [0, 1, 2, 3, 0, 1, 2, 3, 0, 1] },
  { respondent: "  開発者\u0000 ", answers: [3, 3, 3, 3, 3, 3, 3, 3, 3, 3] },
  { respondent: "", answers: [] },
  { respondent: "x".repeat(81), answers: [] },
  { respondent: "dev", answers: [0, 1] },
  { respondent: "dev", answers: [0, 1, 2, 3, 0, 1, 2, 3, 0, 4] },
  { respondent: "dev", answers: [0, 1, 2, 3, 0, 1, 2, 3, 0, 0.5] },
  { respondent: "dev", answers: "0123" },
  [],
  "text",
  null,
];
for (const [index, body] of attemptVectors.entries()) {
  same(`validateAttempt #${index}`, await nodeValue(() => model.validateAttempt(body)),
    await nativeValue("validateAttempt", body));
}
for (const answers of [[0, 1, 2, 3, 0, 1, 2, 3, 0, 1], [3, 3, 3, 3, 3, 3, 3, 3, 3, 3], [1, 2, 3, 0, 1, 2, 3, 0, 1, 2]]) {
  same(`scoreAttempt ${answers.join("")}`, await nodeValue(() => model.scoreAttempt(ready, answers)),
    await nativeValue("scoreAttempt", ready, answers));
}

for (const ms of [Date.parse("2026-12-09T14:59:59.999Z"), Date.parse("2026-12-09T15:00:00.000Z"), 0, 1e12]) {
  same(`jstDate ${ms}`, selection.jstDate(new Date(ms)), await nativeValue("jstDate", ms));
}
// A month outside 1-12 or a day over 31 is not a quiz date on either side (Node checks the invalid Date).
for (const value of ["2026-12-10", "2024-02-29", "2026-02-29", "2026-02-30", "2026-04-31", "2026-12-1", "2026-12-10 ",
  "x", 20261210, null, "0001-01-01", "2026-13-01", "2026-00-10", "2026-12-32"]) {
  same(`isQuizDate ${JSON.stringify(value)}`, selection.isQuizDate(value), await nativeValue("isQuizDate", value));
}
for (const value of ["2026-12-10", "1970-01-01", "1969-12-31", "2026-02-30"]) {
  same(`dayNumber ${value}`, await nodeValue(() => selection.dayNumber(value)), await nativeValue("dayNumber", value));
}
const orderRepositories = [
  { repository: "LUDIARS/beta" }, { repository: "LUDIARS/Alpha" }, { repository: "LUDIARS/alpha" },
  { repository: "LUDIARS/Gamma-2" }, { repository: "LUDIARS/Gamma_1" }, { repository: 5 }, null,
];
for (const date of ["2026-12-10", "2026-12-11", "2026-12-12", "1969-12-30", "2026-13-01"]) {
  if (date === "2026-13-01") continue;
  same(`dailyRepositoryOrder ${date}`, await nodeValue(() => selection.dailyRepositoryOrder(orderRepositories, date)),
    await nativeValue("dailyRepositoryOrder", orderRepositories, date));
}
same("dailyRepositoryOrder empty", selection.dailyRepositoryOrder([], "2026-12-10"),
  await nativeValue("dailyRepositoryOrder", [], "2026-12-10"));
same("dailyRepositoryOrder bad date", await nodeValue(() => selection.dailyRepositoryOrder(orderRepositories, "2026-02-30")),
  await nativeValue("dailyRepositoryOrder", orderRepositories, "2026-02-30"));
const docs = Array.from({ length: 13 }, (_, index) => `spec/feature/${String.fromCharCode(97 + ((index * 7) % 13))}.md`);
for (const date of ["2026-12-10", "2026-12-11", "2027-01-05", "1969-12-31"]) {
  for (const maximum of [undefined, 4, 13]) {
    // Before 1970 the JS index runs negative and reads undefined (null in JSON, "undefined" in a path).
    const nodePicked = await nodeValue(() => selection.pickFeatureDocs([...docs, docs[0]], date, maximum));
    same(`pickFeatureDocs ${date} ${maximum}`, Array.isArray(nodePicked) ? nodePicked.map((path) => path ?? "undefined") : nodePicked,
      await nativeValue("pickFeatureDocs", [...docs, docs[0]], date, ...(maximum === undefined ? [] : [maximum])));
  }
}

const SINCE = "2026-12-09T15:00:00.000Z";
const highRisk = { score: 100, factors: [] };
const mergedPr = (overrides = {}) => ({
  id: "pr-1",
  number: 1,
  repository: "LUDIARS/Beta",
  status: "merged",
  mergeCommitSha: betaSha,
  mergedAt: "2026-12-10T01:00:00.000Z",
  mergeRisk: highRisk,
  title: "変更",
  ...overrides,
});
const subjectVectors = [
  mergedPr(),
  mergedPr({ mergeRisk: { score: 99, factors: [] } }),
  mergedPr({ mergeRisk: null }),
  mergedPr({ status: "open" }),
  mergedPr({ mergedAt: "2026-12-01T00:00:00.000Z" }),
  mergedPr({ mergedAt: "2026-12-09T15:00:00.000Z" }),
  mergedPr({ mergedAt: "2026-12-10T09:00:00+09:00" }),
  mergedPr({ mergedAt: "2026-12-10T08:59:59+09:00" }),
  mergedPr({ mergedAt: null }),
  mergedPr({ mergedAt: "garbage" }),
  mergedPr({ mergeCommitSha: null }),
  mergedPr({ mergeCommitSha: "" }),
  mergedPr({
    mergeRisk: { score: 100, factors: [{ code: "runtime_verification", points: 60 }, { code: "x", points: 40 }] },
    externalVerification: { status: "passed", source: "ci", by: "bot", runId: "1", headSha: betaSha },
    headSha: betaSha,
  }),
  null,
];
for (const [index, pullRequest] of subjectVectors.entries()) {
  same(`isMergeQuizSubject #${index}`, selection.isMergeQuizSubject(pullRequest, { since: SINCE }),
    await nativeValue("isMergeQuizSubject", pullRequest, { since: SINCE }));
}
const candidatePrs = [
  mergedPr({ id: "late", mergedAt: "2026-12-10T05:00:00.000Z" }),
  mergedPr({ id: "early", mergedAt: "2026-12-10T02:00:00.000Z" }),
  mergedPr({ id: "done", mergedAt: "2026-12-10T01:00:00.000Z" }),
  mergedPr({ id: "third", mergedAt: "2026-12-10T06:00:00.000Z" }),
  mergedPr({ id: "tie", mergedAt: "2026-12-10T02:00:00.000Z" }),
];
for (const [limit, existing] of [[undefined, ["merge-done"]], [10, []], [1, ["merge-early"]]]) {
  same(`mergeQuizCandidates ${limit}`,
    selection.mergeQuizCandidates(candidatePrs, { since: SINCE, existingIds: new Set(existing), ...(limit ? { limit } : {}) }),
    await nativeValue("mergeQuizCandidates", candidatePrs, { since: SINCE, existingIds: existing, ...(limit ? { limit } : {}) }));
}

const boundVectors = [
  [[{ path: "a", content: "x".repeat(80) }, { path: "b", content: "y".repeat(80) }, { path: "c", content: "z" }], 100],
  [[{ path: "a", content: "𠮷".repeat(60) }, { path: "b", content: "short" }], 100],
  [[{ path: "a", content: "x".repeat(100) }, { path: "b", content: "y" }], 100],
  [[{ path: "a", content: "abc" }], undefined],
];
for (const [index, [documents, budget]] of boundVectors.entries()) {
  same(`boundDocuments #${index}`, material.boundDocuments(documents, budget),
    await nativeValue("boundDocuments", documents, ...(budget === undefined ? [] : [budget])));
}

for (const date of ["2026-12-10", "2026-12-11"]) {
  for (const repository of REPOSITORIES.slice(0, 3)) {
    same(`collectDailyMaterial ${repository.repository} ${date}`,
      await nodeValue(() => material.collectDailyMaterial({ repository, date })),
      await nativeValue("collectDailyMaterial", { repository, date }));
  }
}
const mergeSubjects = [
  mergedPr({ body: "本文\n".repeat(3000) }),
  mergedPr({ number: null, title: null, body: null }),
  mergedPr({ number: 12, title: "  空白  " }),
];
for (const [index, pullRequest] of mergeSubjects.entries()) {
  same(`collectMergeMaterial #${index}`,
    await nodeValue(() => material.collectMergeMaterial({ repository: REPOSITORIES[0], pullRequest })),
    await nativeValue("collectMergeMaterial", { repository: REPOSITORIES[0], pullRequest }));
}
const dailyMaterial = await material.collectDailyMaterial({ repository: REPOSITORIES[1], date: "2026-12-10" });
const mergeMaterial = await material.collectMergeMaterial({ repository: REPOSITORIES[0], pullRequest: mergedPr() });
for (const [label, subject] of [["daily", dailyMaterial], ["merge", mergeMaterial],
  ["merge without pr", { ...mergeMaterial, pullRequest: null }], ["quotes", { ...dailyMaterial, subject: "\"</script> " }]]) {
  same(`evidencePaths ${label}`, material.evidencePaths(subject), await nativeValue("evidencePaths", subject));
  same(`quizPrompt ${label}`, prompt.quizPrompt(subject), await nativeValue("quizPrompt", subject));
}
const replyVectors = [
  `前置き\n${JSON.stringify({ title: "題\r\nです", questions: questions() })}`,
  `${JSON.stringify({ title: "first", questions: [] })}\n${JSON.stringify({ title: "  second  ", questions: [1] })}`,
  "```json\n{\"title\": 5, \"questions\": []}\n```",
  `{"title": "${"長".repeat(120)}", "questions": []}`,
  "no json here",
  "{\"questions\": \"not an array\"}",
  null,
  "",
];
for (const [index, text] of replyVectors.entries()) {
  same(`parseQuizReply #${index}`, prompt.parseQuizReply(text), await nativeValue("parseQuizReply", text));
}
for (const env of [{ REVISOR_STATE_PATH: join(work, "state", "local-prs.json") }, { REVISOR_DB_PATH: join(work, "db", "revisor.db") }]) {
  same(`resolveQuizDbPath ${Object.keys(env)[0]}`, resolveQuizDbPath(env), await nativeValue("resolveQuizDbPath", env));
}

// ---- the service ----

const START = Date.parse("2026-12-10T01:00:00.000Z");
const validReply = (evidence) => ({ ok: true, stdout: `考えました\n${JSON.stringify({ title: "境界の理解", questions: questions(evidence) })}` });
const fakeKey = ["AKIA", "ABCDEFGHIJKLMNOP"].join("");

function nodeWorld({ path, pullRequests }) {
  const state = { now: START, nextId: 0, replies: [], prompts: [], logs: [], pullRequests };
  const store = new QuizStore({
    path,
    now: () => new Date(state.now).toISOString(),
    createId: () => `attempt-${++state.nextId}`,
  });
  const service = new QuizService({
    store,
    listRepositories: () => REPOSITORIES,
    getRepository: (name) => REPOSITORIES.find((entry) => entry.repository === name) ?? null,
    listPullRequests: () => state.pullRequests,
    review: async (options) => {
      state.prompts.push({ cwd: options.cwd, prompt: options.prompt, readOnly: options.readOnly, purpose: options.purpose,
        effort: options.effort, timeoutMs: options.timeoutMs });
      const reply = state.replies.shift();
      if (!reply) throw new Error("no scripted reply");
      if (reply.throw === "yes") throw new Error(reply.message);
      return reply;
    },
    now: () => new Date(state.now),
    since: SINCE,
    log: (event, fields) => state.logs.push({ event, fields }),
  });
  return { state, store, service };
}

const nodeDir = join(work, "node-quiz");
const nativeDir = join(work, "native-quiz");
const basePrs = [mergedPr({ id: "m1", number: 21, mergedAt: "2026-12-10T00:10:00.000Z" }),
  mergedPr({ id: "m2", number: null, title: null, mergedAt: "2026-12-10T00:20:00.000Z" }),
  mergedPr({ id: "m3", mergedAt: "2026-12-10T00:30:00.000Z" }),
  mergedPr({ id: "low", mergeRisk: { score: 10, factors: [] } })];
const node = nodeWorld({ path: join(nodeDir, "quizzes.db"), pullRequests: basePrs });
await nativeValue("world.open", { path: join(nativeDir, "quizzes.db"), nowMs: START, repositories: REPOSITORIES,
  pullRequests: basePrs, since: SINCE });

async function both(label, nodeWork, call, ...callArgs) {
  const nodeAnswer = await nodeValue(nodeWork);
  const nativeAnswer = await nativeValue(call, ...callArgs);
  same(label, nodeAnswer, nativeAnswer);
  return nodeAnswer;
}
async function queue(reply) {
  node.state.replies.push(reply);
  await nativeValue("world.queueReply", reply);
}
async function setNow(ms) {
  node.state.now = ms;
  await nativeValue("world.setNow", ms);
}
async function settle(label) {
  await node.service.settled();
  await nativeValue("service.settled");
  await both(`${label}: stored quizzes`, () => node.store.list({ limit: 200 }), "store.list", 200);
}

await queue(validReply(["spec/architecture.md"]));
await both("requestDaily", () => node.service.requestDaily({}), "quizService.requestDaily", {});
await settle("daily");
await both("requestDaily again", () => node.service.requestDaily({}), "quizService.requestDaily", {});
await settle("daily ready");
await both("get daily", () => node.service.get("daily-2026-12-10"), "quizService.get", "daily-2026-12-10");
await both("get missing", () => node.service.get("nope"), "quizService.get", "nope");

const answers = [0, 1, 2, 3, 0, 1, 2, 3, 0, 1];
await setNow(START + 1000);
await both("attempt", () => node.service.submitAttempt("daily-2026-12-10", { respondent: "dev", answers }),
  "quizService.submitAttempt", "daily-2026-12-10", { respondent: "dev", answers });
await setNow(START + 2000);
await both("retake", () => node.service.submitAttempt("daily-2026-12-10", { respondent: "dev", answers: Array(10).fill(3) }),
  "quizService.submitAttempt", "daily-2026-12-10", { respondent: "dev", answers: Array(10).fill(3) });
await both("second respondent", () => node.service.submitAttempt("daily-2026-12-10", { respondent: "other", answers: Array(10).fill(1) }),
  "quizService.submitAttempt", "daily-2026-12-10", { respondent: "other", answers: Array(10).fill(1) });
await both("bad attempt", () => node.service.submitAttempt("daily-2026-12-10", { respondent: "", answers }),
  "quizService.submitAttempt", "daily-2026-12-10", { respondent: "", answers });
await both("attempt on missing", () => node.service.submitAttempt("nope", { respondent: "dev", answers }),
  "quizService.submitAttempt", "nope", { respondent: "dev", answers });
await both("attempts stored", () => node.store.listAttempts("daily-2026-12-10"), "store.listAttempts", "daily-2026-12-10");

// Failures of the generation, one day each.
const failing = [
  ["2026-12-11", null, validReply(["README.md"]).stdout.replace("README.md", "spec/nowhere.md")],
  ["2026-12-12", null, { ok: false, exitCode: 2, stdout: "" }],
  ["2026-12-13", null, { ok: false, stdout: "" }],
  ["2026-12-14", null, { ok: true, stdout: "no json" }],
  ["2026-12-15", null, { ok: true, stdout: JSON.stringify({ title: `key ${fakeKey}`, questions: questions(["README.md"]) }) }],
  ["2026-12-16", null, { throw: "yes", message: "model crashed" }],
  ["2026-12-17", "LUDIARS/Empty", null],
  ["2026-12-18", "LUDIARS/Gone", null],
];
for (const [date, repository, reply] of failing) {
  if (reply) await queue(typeof reply === "string" ? { ok: true, stdout: reply } : reply);
  await both(`requestDaily ${date}`, () => node.service.requestDaily({ date, repository }), "quizService.requestDaily", { date, repository });
  await settle(`settled ${date}`);
}
await both("requestDaily bad date", () => node.service.requestDaily({ date: "2026-02-30" }), "quizService.requestDaily", { date: "2026-02-30" });
await both("requestDaily month 13", () => node.service.requestDaily({ date: "2026-13-01" }), "quizService.requestDaily", { date: "2026-13-01" });
await both("requestDaily unregistered", () => node.service.requestDaily({ date: "2026-12-19", repository: "LUDIARS/Nope" }),
  "quizService.requestDaily", { date: "2026-12-19", repository: "LUDIARS/Nope" });

// Retry a failed day until it is ready, and refuse the fourth try.
await queue({ ok: false, exitCode: 1, stdout: "" });
await both("retry 1", () => node.service.retry("daily-2026-12-12"), "quizService.retry", "daily-2026-12-12");
await settle("retry 1");
await queue(validReply(["spec/architecture.md"]));
await both("retry 2", () => node.service.retry("daily-2026-12-12"), "quizService.retry", "daily-2026-12-12");
await settle("retry 2");
await both("retry ready", () => node.service.retry("daily-2026-12-12"), "quizService.retry", "daily-2026-12-12");
await queue({ ok: false, exitCode: 1, stdout: "" });
await both("retry 13 a", () => node.service.retry("daily-2026-12-13"), "quizService.retry", "daily-2026-12-13");
await settle("retry 13 a");
await queue({ ok: false, exitCode: 1, stdout: "" });
await both("retry 13 b", () => node.service.retry("daily-2026-12-13"), "quizService.retry", "daily-2026-12-13");
await settle("retry 13 b");
await both("retry 13 c", () => node.service.retry("daily-2026-12-13"), "quizService.retry", "daily-2026-12-13");
await both("retry missing", () => node.service.retry("nope"), "quizService.retry", "nope");

// Merge quizzes: two per sweep, oldest first. The two generations of one sweep
// run at once, and in C++ on two threads, so which one takes which queued reply
// is not fixed: both get the same reply.
await queue(validReply(["spec/architecture.md", "src.mjs"]));
await queue(validReply(["spec/architecture.md", "src.mjs"]));
await both("sweep 1", () => node.service.sweepMerged(), "quizService.sweepMerged");
await settle("sweep 1");
// Each later sweep runs a second on, so the merge quizzes differ in created_at.
// Quizzes made in the same millisecond have no fixed order in the list: SQLite
// picks it by its query plan, and Node 24's SQLite picks another than ours.
await setNow(START + 3000);
await queue({ ok: true, stdout: JSON.stringify({ title: "", questions: questions(["spec/architecture.md"]) }) });
await both("sweep 2", () => node.service.sweepMerged(), "quizService.sweepMerged");
await settle("sweep 2");
await both("sweep 3", () => node.service.sweepMerged(), "quizService.sweepMerged");
// A failed merge quiz whose PR is gone has no material on retry.
await queue({ ok: false, exitCode: 3, stdout: "" });
const withExtra = [...basePrs, mergedPr({ id: "m4", number: 40, mergedAt: "2026-12-10T00:40:00.000Z" })];
node.state.pullRequests = withExtra;
await nativeValue("world.setPullRequests", withExtra);
await setNow(START + 4000);
await both("sweep 4", () => node.service.sweepMerged(), "quizService.sweepMerged");
await settle("sweep 4");
node.state.pullRequests = basePrs;
await nativeValue("world.setPullRequests", basePrs);
await both("retry merge without pr", () => node.service.retry("merge-m4"), "quizService.retry", "merge-m4");
await settle("retry merge without pr");

// A generation left behind by a dead process is settled as interrupted once it is stale.
const orphan = { id: "daily-2026-11-30", kind: "daily", date: "2026-11-30", repository: null, title: "デイリークイズ 2026-11-30" };
await both("orphan create", () => node.store.createIfAbsent(orphan), "store.createIfAbsent", orphan);
await both("orphan generating", () => node.store.update(orphan.id, { status: "generating" }), "store.update", orphan.id, { status: "generating" });
await setNow(START + 14 * 60 * 1000);
await both("recover early", () => node.service.recoverInterrupted(), "service.recoverInterrupted");
await both("orphan still generating", () => node.store.get(orphan.id), "store.get", orphan.id);
await setNow(START + 16 * 60 * 1000);
await both("recover late", () => node.service.recoverInterrupted(), "service.recoverInterrupted");
await both("orphan interrupted", () => node.store.get(orphan.id), "store.get", orphan.id);

for (const [label, input] of [["list", {}], ["list daily", { kind: "daily" }], ["list merge", { kind: "merge", limit: 2 }],
  ["list limit 0", { limit: 0 }], ["list limit 999", { limit: 999 }], ["list limit 2.5", { limit: 2.5 }], ["list bad kind", { kind: "weekly" }]]) {
  await both(label, () => node.service.list({ kind: input.kind ?? null, limit: input.limit }), "quizService.list",
    { kind: input.kind ?? null, ...(input.limit === undefined ? {} : { limit: input.limit }) });
}

// The calls and log lines of generations that ran at once come in no fixed order.
const unordered = (items) => items.map((item) => JSON.stringify(item)).sort();
const nodePrompts = node.state.prompts;
same("prompts", unordered(nodePrompts), unordered(await nativeValue("world.prompts")));
const logShape = (logs) => unordered(logs.map((entry) => ({ event: entry.event, repository: entry.fields.repository })));
same("logs", logShape(node.state.logs), logShape(await nativeValue("world.logs")));

// The scenario reached every outcome it means to compare.
const outcomes = Object.fromEntries(node.store.list({ limit: 200 }).map((quiz) => [quiz.id, quiz.failure?.code ?? quiz.status]));
same("outcomes", outcomes, {
  "merge-m4": "no_material",
  "merge-m3": "ready",
  "merge-m2": "ready",
  "merge-m1": "ready",
  "daily-2026-12-18": "no_material",
  "daily-2026-12-17": "no_material",
  "daily-2026-12-16": "internal_error",
  "daily-2026-12-15": "leakage",
  "daily-2026-12-14": "unparseable_reply",
  "daily-2026-12-13": "model_failed",
  "daily-2026-12-12": "ready",
  "daily-2026-12-11": "invalid_shape",
  "daily-2026-12-10": "ready",
  "daily-2026-11-30": "interrupted",
});

// Each side reads the other's file: the record format is shared.
const ownQuizzes = JSON.parse(JSON.stringify(node.store.list({ limit: 200 })));
const ownAttempts = node.store.listAttempts("daily-2026-12-10");
node.store.close();
await nativeValue("world.close");
const crossNode = new QuizStore({ path: join(nativeDir, "quizzes.db") });
same("node reads native quizzes", JSON.parse(JSON.stringify(crossNode.list({ limit: 200 }))), ownQuizzes);
same("node reads native attempts", crossNode.listAttempts("daily-2026-12-10"), ownAttempts);
crossNode.close();
await nativeValue("world.open", { path: join(nodeDir, "quizzes.db"), nowMs: START, repositories: REPOSITORIES, pullRequests: [], since: SINCE });
same("native reads node quizzes", await nativeValue("store.list", 200), ownQuizzes);
same("native reads node attempts", await nativeValue("store.listAttempts", "daily-2026-12-10"), ownAttempts);
await nativeValue("world.close");

child.stdin.end();
await new Promise((resolveExit) => child.on("exit", resolveExit));
rmSync(work, { recursive: true, force: true });
console.log(`quiz parity: ${compared} comparisons, ${failures} differences`);
process.exit(failures === 0 ? 0 : 1);
