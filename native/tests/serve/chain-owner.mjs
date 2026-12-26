#!/usr/bin/env node
// One server at a time has the chains of a state DB (spec/interface/local-pr.md; AIFormat protocol/stateful-process-chain.md):
// a second server answers everything else, and goes on with the same chains once the first has ended or was killed.
//
//   node native/tests/serve/chain-owner.mjs --bin <build>/revisor-native
import { DatabaseSync } from "node:sqlite";
import { randomUUID } from "node:crypto";
import { rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { cleanUp, expect, finish, waitFor } from "./harness.mjs";
import { hold, open, readUntil, unit } from "./review-fixture.mjs";

const servers = [await open()];
const [first] = servers;
const refused = (answer) => answer.status === 503 && answer.value.error?.code === "CHAIN_UNAVAILABLE" && answer.value.error.retryable === true;
const chainPath = (chain) => `/api/chains/${chain}/1`;
const rows = () => {
  const db = new DatabaseSync(join(first.directory, "revisor.db"), { readOnly: true });
  try { return db.prepare("SELECT chain, record FROM review_chains").all(); } finally { db.close(); }
};
/** The first answer of `server` that is not a refusal. */
const takenOver = (server, chain) => waitFor(async () => {
  const answer = await server.api("GET", `${chainPath(chain)}?afterSeq=0`);
  return answer.status === 200 ? answer : null;
}, 10_000);
const same = (left, right) => JSON.stringify(left?.value) === JSON.stringify(right?.value);

try {
  writeFileSync(hold, "");
  const id = (await first.submit("feat/ready")).value.pullRequest?.id;
  const chain = await waitFor(async () => (await first.api("GET", `/api/local-prs/${id}`)).value.pullRequest.reviewChain, 10_000);
  const before = await readUntil(first.api, chain, (answer) => unit(answer, "head")?.status === "running");
  expect("the first server follows the review", unit(before, "head")?.status === "running", before);

  servers.push(await open());
  const second = servers[1];
  const read = await second.api("GET", `${chainPath(chain)}?afterSeq=0`);
  expect("the second server refuses to read the chain", refused(read), read);
  const cancel = await second.api("POST", `${chainPath(chain)}/cancel`, { cancelId: "c1", reason: "not-needed" });
  expect("to cancel it", refused(cancel), cancel);
  const start = await second.retry(id, randomUUID());
  expect("and to start one", refused(start), start);
  const page = await second.connect();
  page.send({ type: "chain.read", requestId: 1, chain, call: "1", afterSeq: 0 });
  expect("over the WebSocket too", (await page.take((message) => message.type === "chain.error"))?.code === "CHAIN_UNAVAILABLE", page.messages);
  const detail = await second.api("GET", `/api/local-prs/${id}`);
  expect("it answers the rest", detail.status === 200 && detail.value.pullRequest.checkStatus === "running" && !("reviewChain" in detail.value.pullRequest),
    detail);
  const kept = await first.api("GET", `${chainPath(chain)}?afterSeq=0`);
  expect("the first server's chain is as it was", same(kept, before) && rows().length === 1 && rows()[0].record === null, { kept, rows: rows() });

  await first.stop();
  const after = await takenOver(second, chain);
  expect("once the first has stopped, the second goes on with the same chain", same(after, before), { before, after });

  servers.push(await open());
  const third = servers[2];
  expect("a third server waits as the second did", refused(await third.api("GET", `${chainPath(chain)}?afterSeq=0`)), chain);
  await second.stop("SIGKILL");
  expect("and goes on once the second was killed", same(await takenOver(third, chain), before), chain);

  rmSync(hold);
  const over = await readUntil(third.api, chain, (answer) => answer.value.chainState !== "pending");
  expect("the review went on all the time and ends with its verdict", over.value.chainState === "succeeded"
    && unit(over, "verdict")?.status === "succeeded", over);
  expect("it had one chain", rows().length === 1, rows());
} finally {
  rmSync(hold, { force: true });
  for (const server of servers) await server.stop();
  cleanUp();
}
finish("chain owner");
