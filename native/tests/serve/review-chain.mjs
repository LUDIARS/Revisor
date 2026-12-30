#!/usr/bin/env node
// A review followed as a chain (spec/interface/local-pr.md, local-pr.review) through `revisor-native serve` and the real
// review worker, with an Anatomia that answers when the test lets it: the page's answer comes within a second, the
// server's restart does not lose the review, and a newer review ends the older chain.
//
//   node native/tests/serve/review-chain.mjs --bin <build>/revisor-native
import { rmSync, writeFileSync } from "node:fs";
import { randomUUID } from "node:crypto";
import { cleanUp, expect, finish, waitFor } from "./harness.mjs";
import { broken, free, hold, move, open, readUntil, unit } from "./review-fixture.mjs";

let server = await open();
try {
  // The analysis fails the first time, so the review after it runs every stage again.
  writeFileSync(broken, "");
  const id = (await server.submit("feat/ready")).value.pullRequest?.id;
  const settled = () => waitFor(async () => {
    const { value } = await server.send("GET", `/v1/local-prs/${id}`);
    return ["queued", "running"].includes(value.pullRequest?.checkStatus) ? null : value.pullRequest;
  }, 30_000);
  expect("the first review ended", Boolean(await settled()), "still running");
  rmSync(broken);

  const chain = randomUUID();
  writeFileSync(hold, "");
  const started = await server.retry(id, chain);
  expect("the review is accepted within two seconds", started.status === 200 && started.value.chainState === "pending" && started.ms < 2000, started);
  expect("its PR is in the data", started.value.data?.localPrId === id, started.value);
  const again = await server.retry(id, chain);
  expect("the same request joins it", again.status === 200 && again.value.chain === chain, again);
  const second = await server.retry(id, randomUUID());
  expect("another review of the same PR is refused", second.status === 409 && second.value.error?.code === "REVISOR_REVIEW_IN_PROGRESS", second);
  const analysis = await readUntil(server.api, chain, (answer) => unit(answer, "head")?.status === "running");
  expect("the stage the worker is in can be read", unit(analysis, "workspace")?.status === "succeeded", analysis);

  await server.stop();
  server = await open();
  const after = await server.api("GET", `/api/chains/${chain}/1?afterSeq=0`);
  expect("a restarted server has the same units", after.value.chainState === "pending"
    && JSON.stringify(after.value) === JSON.stringify(analysis.value), { before: analysis.value, after: after.value });
  rmSync(hold);
  const over = await readUntil(server.api, chain, (answer) => answer.value.chainState !== "pending");
  const record = await settled();
  expect("the chain ends with the PR's verdict", over.value.chainState === "succeeded"
    && over.value.data.checkStatus === record.checkStatus && unit(over, "verdict")?.status === "succeeded", over);
  expect("the record tells under which rules and tests it was reviewed", record.reviewBasis?.attemptId === record.jobId
    && record.reviewBasis.headSha === record.reviewedHeadSha
    && [record.reviewBasis.reviewPolicyVersion, record.reviewBasis.testDefinitionVersion].every((version) => /^[0-9a-f]{16}$/.test(version)), record.reviewBasis);
  expect("every stage is named", ["queue", "workspace", "checks", "leakage", "analysis", "head", "tests", "verdict"]
    .every((name) => unit(over, name)?.status === "succeeded"), over.value.trace);

  const bundles = over.value.trace.filter((row) => row.name === "bundle");
  expect("every registered test is a unit with its result", JSON.stringify(bundles.map((row) => [row.key, row.status, row.result?.status]))
    === JSON.stringify([["unit", "succeeded", "passed"], ["test-2", "succeeded", "passed"]]), over.value.trace);
  expect("the setup says which tests follow", JSON.stringify(unit(over, "setup")?.result?.bundles?.map((row) => row.names))
    === JSON.stringify([["unit"], ["結合テスト"]]), unit(over, "setup"));

  // The head moves while the review runs: the review of the new head takes the place of the older one.
  move("ready again\n");
  writeFileSync(hold, "");
  const outrun = randomUUID();
  const next = await server.retry(id, outrun);
  expect("a further review is accepted", next.status === 200, next);
  const held = await readUntil(server.api, outrun, (answer) => unit(answer, "head")?.status === "running");
  expect("it is in the analysis", unit(held, "head")?.status === "running", held);
  move("ready once more\n");
  const newer = randomUUID();
  const replaced = await server.retry(id, newer);
  expect("the new head is accepted", replaced.status === 200, replaced);
  const superseded = await readUntil(server.api, outrun, (answer) => answer.value.chainState !== "pending");
  expect("the chain of the old head is superseded, not passed", superseded.value.chainState === "failed"
    && superseded.value.trace.find((row) => row.unit === "1")?.error?.kind === "superseded" && superseded.value.data.checkStatus !== "test_ok", superseded);
  rmSync(hold);
  const newest = await readUntil(server.api, newer, (answer) => answer.value.chainState !== "pending");
  expect("the review of the new head ends", newest.value.chainState === "succeeded"
    && newest.value.data.headSha === free.git("rev-parse", "feat/ready"), newest);

  const missing = await server.retry("none", randomUUID());
  expect("an unknown PR is named", missing.status === 404 && missing.value.error?.code === "REVISOR_LOCAL_PR_NOT_FOUND", missing);
  const outside = await server.send("GET", `/api/chains/${chain}/1?afterSeq=0`);
  expect("a chain is only read with the page's session", outside.status === 403, outside);
} finally {
  rmSync(hold, { force: true });
  await server.stop();
  cleanUp();
}
finish("review chain");
