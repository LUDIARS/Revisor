// Parity inputs for the function-level complexity comparison and the pure half of the risk
// reassessment cycle. Made-up snapshots and records from a seeded generator; no real data.

import { generator } from "./decision-vectors.mjs";

const METRIC = "call-out-degree-plus-one";
const NAMES = ["parse", "render", "load", "save", "merge", "plan", "gate", "score", "a", "b"];
const HASHES = ["h1", "h2", "h3", "h4", "h5", null];

function rowOf(g) {
  const row = { key: `${g.pick(NAMES)}:${g.int(3)}`, structuralHash: g.pick(HASHES), value: g.int(9) + 1 };
  if (g.chance(0.006)) row.key = g.pick(["", 5, null]);
  if (g.chance(0.006)) row.structuralHash = g.pick([undefined, 7]);
  if (g.chance(0.006)) row.value = g.pick([0, 1.5, "3", -1, null]);
  return row;
}

function snapshotOf(g, rows) {
  const snapshot = { version: 1, metric: METRIC, functions: rows };
  if (g.chance(0.015)) snapshot.version = g.pick([2, "1", null]);
  if (g.chance(0.015)) snapshot.metric = "other";
  if (g.chance(0.015)) snapshot.functions = g.pick([null, "x", {}]);
  return snapshot;
}

// The head mostly keeps the base's rows: same row, a grown or shrunk value, a moved body
// (new key, same hash), a dropped row, and some new rows.
function headRowsOf(g, base) {
  const rows = [];
  for (const row of base) {
    const roll = g.random();
    if (roll < 0.1) continue;
    if (roll < 0.4) rows.push({ ...row });
    else if (roll < 0.65) rows.push({ ...row, value: Math.max(1, row.value + g.int(6) - 2) });
    else if (roll < 0.8) rows.push({ ...row, structuralHash: g.pick(HASHES), value: row.value + g.int(4) });
    else rows.push({ ...row, key: `${g.pick(NAMES)}:moved${g.int(2)}` });
  }
  for (let i = g.int(3); i > 0; i -= 1) rows.push(rowOf(g));
  return rows;
}

function sideOf(g, snapshot, functions) {
  const side = {};
  g.maybe(side, "complexity", { functions, score: g.pick([g.int(100), 55.5, "70", undefined]) }, 0.02);
  g.maybe(side, "functionComplexity", snapshot, 0.02);
  return side;
}

function complexityCalls(g, push, count) {
  for (let index = 0; index < count; index += 1) {
    const base = Array.from({ length: g.int(8) }, () => rowOf(g));
    const head = headRowsOf(g, base);
    const baseCount = g.chance(0.97) ? base.length : base.length + 1;
    const headCount = g.chance(0.97) ? head.length : g.pick([head.length - 1, "3", null]);
    const before = sideOf(g, snapshotOf(g, base), baseCount);
    const after = sideOf(g, snapshotOf(g, head), headCount);
    push("complexity-comparison.compareComplexity", [before, after]);
  }
  const row = (key, structuralHash, value) => ({ key, structuralHash, value });
  const side = (functions) => ({
    complexity: { functions: functions.length, score: 80 },
    functionComplexity: { version: 1, metric: METRIC, functions },
  });
  for (const [before, after] of [
    [side([row("a", "h", 1), row("a", "h", 2)]), side([row("a", "h", 3)])],
    [side([row("a", "h", 1)]), side([row("a", "h", 1), row("a", "g", 5)])],
    [side([row("a", "h", 1), row("b", "h", 2)]), side([row("c", "h", 4), row("d", "h", 4)])],
    [side([row("a", "h", 1)]), side([row("z", "h", 4)])],
    [side([row("a", null, 1)]), side([row("a", null, 9)])],
    [side([row("a", "h", 1)]), side([row("a", "h", 9)])],
    [side([]), side([row("a", "h", 3)])],
    [side([null]), side([])],
    [{ complexity: { functions: 0, score: 100 } }, { complexity: { score: 90 } }],
    [undefined, undefined],
    [null, {}],
  ]) push("complexity-comparison.compareComplexity", [before, after]);
}

const STATES = ["held", "completed", "completed", "completed", "reserved", "reserved", "failed", "other", undefined, null];

function cycleOf(g) {
  const cycle = {};
  g.maybe(cycle, "state", g.pick(STATES), 0.1);
  g.maybe(cycle, "originJobId", g.pick(["j1", "j2", null, 3]), 0.2);
  g.maybe(cycle, "attempts", 1, 0.5);
  g.maybe(cycle, "jobId", "old", 0.7);
  g.maybe(cycle, "reviewedHeadSha", "old", 0.7);
  return cycle;
}

function riskPullRequestOf(g) {
  const pr = {};
  g.maybe(pr, "status", g.pick(["open", "open", "merged", "closed"]), 0.05);
  g.maybe(pr, "checkStatus", g.pick(["test_ok", "test_ok", "queued", "running", "action_required", "failed"]), 0.05);
  g.maybe(pr, "mergeRisk", { score: g.pick([100 + g.int(100), g.int(99), 99, 100, 101, "120", 100.5, null]), factors: [] }, 0.1);
  g.maybe(pr, "riskReassessment", cycleOf(g), 0.4);
  if (g.chance(0.15)) pr.humanQuestion = g.pick(["どちらにしますか", "", null]);
  if (g.chance(0.15)) {
    pr.reviewer = "genius";
    pr.reasons = ["Genius 判断カードには人間の判断が必要です"];
    pr.geniusGuidance = { cards: [{ id: "c" }] };
  }
  return pr;
}

function riskCalls(g, push, count) {
  for (let index = 0; index < count; index += 1) {
    const pr = riskPullRequestOf(g);
    push("risk-reassessment.riskReassessmentAction", [pr, g.pick([true, true, false, undefined, 1, ""])]);
    const job = {};
    g.maybe(job, "id", g.pick(["j1", "j2", "j3"]), 0.1);
    g.maybe(job, "request", { riskReassessment: g.pick([true, true, false, "true", undefined]), headSha: g.pick(["h", undefined]) }, 0.05);
    g.maybe(job, "result", { reviewedHeadSha: g.pick(["r", null, undefined]) }, 0.3);
    push("risk-reassessment.completedRiskCycle", [pr, job, g.pick([undefined, true, false, 0, "x"])]);
  }
  push("risk-reassessment.resetRiskCycleProjection", []);
  for (const args of [[null, true], [undefined, true], ["x", true], [{}, true]]) push("risk-reassessment.riskReassessmentAction", args);
  const open = (fields) => ({ status: "open", checkStatus: "test_ok", ...fields });
  for (const pr of [
    open({ mergeRisk: { score: 40 }, riskReassessment: { state: "completed" } }),
    open({ mergeRisk: { score: 99.5 }, riskReassessment: { state: "completed" } }),
    open({ mergeRisk: { score: 100 }, riskReassessment: { state: "completed" } }),
    open({ checkStatus: "failed", mergeRisk: { score: 10 }, riskReassessment: { state: "completed" } }),
    open({ mergeRisk: { score: 140 } }),
    open({ mergeRisk: { score: 140 }, humanQuestion: "?" }),
    open({ mergeRisk: { score: 140 }, riskReassessment: { state: "held" } }),
    open({ mergeRisk: { score: 140 }, riskReassessment: { state: "reserved" } }),
    open({ mergeRisk: { score: 140 }, riskReassessment: { state: "failed" } }),
    open({ mergeRisk: { score: 140 }, riskReassessment: null }),
    open({ checkStatus: "running", mergeRisk: { score: 140 } }),
  ]) push("risk-reassessment.riskReassessmentAction", [pr, true]);
  const reserved = { riskReassessment: { state: "reserved", originJobId: "j0" } };
  for (const args of [
    [undefined, {}], [null, {}], [{}, undefined], [reserved, undefined], [reserved, {}], [reserved, { id: "j0" }],
    [reserved, { id: "j1", request: { riskReassessment: true } }],
    [{ riskReassessment: { state: "reserved", jobId: "x", reviewedHeadSha: "y" } }, { request: { riskReassessment: true } }],
    [{ riskReassessment: "reserved" }, {}],
  ]) push("risk-reassessment.completedRiskCycle", args);
}

export function reviewCycleCalls({ seed = 20261215, count = 1200 } = {}) {
  const calls = [];
  const g = generator(seed);
  const push = (fn, args) => {
    const wire = [...args];
    while (wire.length > 0 && wire.at(-1) === undefined) wire.pop();
    calls.push({ fn, args: wire.map((arg) => (arg === undefined ? null : JSON.parse(JSON.stringify(arg)))) });
  };
  complexityCalls(g, push, count);
  riskCalls(g, push, count);
  return calls;
}
