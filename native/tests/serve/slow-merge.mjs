#!/usr/bin/env node
// What `revisor-native serve` answers while a merge is stuck in git (a `git` on PATH that hangs):
// health, the list, the release state and a submission within a second, although the submitted
// repository has no merge clone yet; and a head that conflicts with its base comes back from the review
// worker as action_required. The Node modules only seed the state DB.
//
//   node native/tests/serve/slow-merge.mjs --bin <build>/revisor-native
import { execFileSync } from "node:child_process";
import { chmodSync, existsSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { checkout, cleanUp, expect, finish, load, root, serve, tools, waitFor } from "./harness.mjs";

const { tryAcquireLock } = await load("src/file-lock.mjs");
const LIMIT_MS = 1000;
const marker = join(root, "merge-is-in-git");
const release = join(root, "let-git-go");

// Every clone and fetch hangs until the test lets it go, as over a large repository.
const realGit = execFileSync("sh", ["-c", "command -v git"], { encoding: "utf8" }).trim();
writeFileSync(join(tools, "git"), `#!/bin/sh
for argument in "$@"; do
  case "$argument" in
    clone|fetch)
      : > "${marker}"
      waited=0
      while [ ! -e "${release}" ] && [ $waited -lt 300 ]; do sleep 0.1; waited=$((waited + 1)); done ;;
  esac
done
exec "${realGit}" "$@"
`);
chmodSync(join(tools, "git"), 0o755);

const held = checkout("Held");
const free = checkout("Free");

async function duringMerge() {
  const { send, submit, stop, seeded: merging } = await serve("merging", { "Example/Held": held, "Example/Free": free }, async (store) => {
    // A held presence lock stands in for a running worker, so no review starts.
    tryAcquireLock(join(root, "merging", "revisor.db.worker"), { label: "worker" });
    const created = await store.createPullRequest({ repository: "Example/Held", title: "審査済み", body: "本文", author: "author",
      headRef: "feat/ready", baseRef: "main", baseSha: held.base, headSha: held.ready });
    return store.updatePullRequest(created.id, { checkStatus: "test_ok", reviewedHeadSha: held.ready });
  });
  try {
    let merged = null;
    const merge = send("POST", `/v1/local-prs/${merging.id}/merge`, {}).then((answer) => { merged = answer; });
    expect("the merge reached git", await waitFor(() => existsSync(marker), 10_000), "no clone or fetch started");
    const answers = {
      health: await send("GET", "/api/health"),
      list: await send("GET", "/v1/local-prs"),
      "release state": await send("GET", "/v1/repositories/Example%2FFree/release-state"),
      submission: await submit("feat/ready"),
    };
    expect("the merge is still running", merged === null, merged);
    for (const [label, answer] of Object.entries(answers)) {
      expect(`${label} within ${LIMIT_MS} ms`, answer.status < 300 && answer.ms < LIMIT_MS, answer);
    }
    const queued = answers.submission.value.pullRequest;
    expect("the submission is queued", queued?.checkStatus === "queued" && Boolean(queued.jobId), answers.submission);
    const closing = await send("POST", `/v1/local-prs/${merging.id}/close`, { reason: "取り下げ" });
    expect("a PR being merged cannot be closed", closing.status === 400 && /being merged/.test(closing.value.error)
      && closing.value.code === "REVISOR_MERGE_IN_PROGRESS", closing);
    const early = await send("POST", `/v1/local-prs/${queued.id}/close`, { reason: "取り下げ" });
    expect("closing a queued PR names the review", early.status === 400 && early.value.code === "REVISOR_REVIEW_IN_PROGRESS", early);
    const bare = await send("POST", `/v1/local-prs/${queued.id}/close`, {});
    expect("closing needs a reason", bare.status === 400 && bare.value.code === "REVISOR_INVALID_ARGUMENT", bare);
    const unknown = await send("POST", "/v1/local-prs/none/close", { reason: "取り下げ" });
    expect("an unknown PR is named", unknown.status === 400 && unknown.value.code === "REVISOR_LOCAL_PR_NOT_FOUND", unknown);
    writeFileSync(release, "");
    await merge;
    expect("the merge ended once git went on", merged !== null, merged);
  } finally {
    writeFileSync(release, "");
    await stop();
  }
}

async function conflictingSubmission() {
  // The base moves under feat/clash and feat/ready.
  writeFileSync(join(free.path, "file.txt"), "moved\n");
  free.git("commit", "-q", "-am", "base が進む");
  const { send, submit, stop, seeded } = await serve("clashing", { "Example/Free": free }, async (store) => {
    const pull = async (title, checkStatus) => {
      const created = await store.createPullRequest({ repository: "Example/Free", title, body: "本文", author: "author",
        headRef: "feat/ready", baseRef: "main", baseSha: free.base, headSha: free.ready });
      return (await store.updatePullRequest(created.id, { checkStatus, reviewedHeadSha: free.ready })).id;
    };
    return { ready: await pull("審査済み", "test_ok"), failed: await pull("審査で差し戻し", "action_required") };
  });
  try {
    const conflict = await send("POST", `/v1/local-prs/${seeded.ready}/merge`, {});
    expect("a conflicting merge is named", conflict.status === 400 && conflict.value.code === "REVISOR_MERGE_CONFLICT", conflict);
    const gate = await send("POST", `/v1/local-prs/${seeded.failed}/merge`, {});
    expect("a merge before the gate is named", gate.status === 400 && gate.value.code === "REVISOR_GATE_NOT_PASSED", gate);
    const clash = await submit("feat/clash");
    const id = clash.value.pullRequest?.id;
    expect("a conflicting submission is accepted", clash.status < 300 && Boolean(id), clash);
    const settled = await waitFor(async () => {
      const { value } = await send("GET", `/v1/local-prs/${id}`);
      return ["queued", "running"].includes(value.pullRequest?.checkStatus) ? null : value.pullRequest;
    }, 30_000);
    expect("the worker gives it back with the conflict", settled?.checkStatus === "action_required"
      && /conflicts with the current 'main' in 1 file\(s\): "file\.txt"/.test(settled.reasons?.[0] ?? "") && !settled.reviewedHeadSha, { reasons: settled?.reasons, checkStatus: settled?.checkStatus, reviewedHeadSha: settled?.reviewedHeadSha });
  } finally {
    await stop();
  }
}

try {
  await duringMerge();
  await conflictingSubmission();
} finally {
  cleanUp();
}
finish("slow merge");
