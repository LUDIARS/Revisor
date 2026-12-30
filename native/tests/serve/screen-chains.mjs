#!/usr/bin/env node
// What an open page learns of a review it did not start (spec/interface/local-pr.md, local-pr.events): the changes the
// review worker writes in its own process, the review's chain in the PR, and the chain's units pushed over the page's
// WebSocket.
//
//   node native/tests/serve/screen-chains.mjs --bin <build>/revisor-native
import { rmSync, writeFileSync } from "node:fs";
import { cleanUp, expect, finish, waitFor } from "./harness.mjs";
import { free, hold, open } from "./review-fixture.mjs";

const server = await open();
try {
  const page = await server.connect();
  writeFileSync(hold, "");
  const id = (await server.submit("feat/ready")).value.pullRequest?.id;
  const changed = (check) => (message) => message.type === "pull_request.updated" && message.pullRequestId === id && message.checkStatus === check;
  const running = await page.take(changed("running"));
  expect("the page hears that the worker took the review", running?.repository === "Example/Free" && running.number === 1, page.messages);

  const chain = await waitFor(async () => (await server.api("GET", `/api/local-prs/${id}`)).value.pullRequest.reviewChain, 5000);
  expect("the PR names the chain of its review", /^[0-9a-f-]{36}$/.test(chain ?? ""), chain);
  page.send({ type: "chain.read", requestId: 1, chain, call: "1", afterSeq: 0 });
  const response = await page.take((message) => message.type === "chain.response");
  const names = response?.envelope.trace.map((row) => row.name) ?? [];
  expect("the page reads the units so far", names.includes("queue") && names.includes("workspace"), response);
  const inAnalysis = (message) => message.type?.startsWith("chain.") && message.envelope?.trace.some((row) => row.name === "head" && row.status === "running");
  expect("the stage the worker is in is pushed", Boolean(await page.take(inAnalysis)), page.messages);

  page.send({ type: "chain.cancel", requestId: 2, chain, call: "1", cancelId: "c1", reason: "not-needed" });
  expect("a cancel is refused by name", (await page.take((message) => message.type === "chain.error" && message.requestId === 2))?.code === "CHAIN_CANCEL_UNSUPPORTED",
    page.messages.at(-1));

  // Another page takes the pushes over; the first one keeps the events.
  const other = await server.connect();
  other.send({ type: "chain.read", requestId: 5, chain, call: "1", afterSeq: 0 });
  await other.take((message) => message.type === "chain.response");
  rmSync(hold);
  const last = await other.take((message) => message.type === "chain.push" && message.envelope.chainState !== "pending", 20_000);
  expect("the end is pushed with the verdict", last?.requestId === 5 && last.envelope.chainState === "succeeded"
    && last.envelope.data.localPrId === id && last.envelope.data.headSha === free.git("rev-parse", "feat/ready"), last);
  const verdict = last?.envelope.data.checkStatus;
  expect("the first page hears the verdict as an event", Boolean(await page.take(changed(verdict))), { verdict, messages: page.messages.slice(-5) });
  expect("once it is over the PR names no chain", (await server.api("GET", `/api/local-prs/${id}`)).value.pullRequest.reviewChain === undefined, id);

  page.send("not json");
  page.send({ type: "hello" });
  page.send({ type: "chain.read", requestId: 3, chain, call: "1", afterSeq: 0 });
  expect("what is not about a chain is ignored", Boolean(await page.take((message) => message.type === "chain.response" && message.requestId === 3)), page.messages.at(-1));
  page.send({ type: "chain.start", requestId: 4 });
  expect("an unknown message about chains ends the connection", await page.closed(), "still open");
  other.close();
} finally {
  await server.stop();
  cleanUp();
}
finish("screen chains");
