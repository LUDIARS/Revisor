import { readFileSync } from "node:fs";
import { inspectBaseDivergence, needsAttention } from "./base-divergence.mjs";
import {
  validateFastLanePromotion,
  validatePullRequestSubmission,
  validateRepositoryRegistration,
} from "./local-contracts.mjs";
import {
  assertRepositoryWorkflow,
  resolveRepositoryWorkflow,
} from "./repository-workflow.mjs";
import {
  LONG_API_TIMEOUT_MS,
  RevisorApiError,
  createRevisorApiClient,
} from "./revisor-api-client.mjs";

const LOCAL_COMMANDS = new Set([
  "pr:submit",
  "pr:list",
  "pr:show",
  "pr:retry",
  "pr:fast-lane",
  "pr:close",
  "pr:merge",
  "pr:bypassed",
  "pr:unsynced",
  "pr:bypass-reviewed",
  "repo:register",
  "repo:list",
  "repo:divergence",
  "repo:set-workflow",
  "queue:status",
  "sweep",
  "publish-pending",
]);

/**
 * local PR 操作の CLI 面。 状態 DB は開かず、 Revisor サーバの loopback API を呼ぶ
 * (spec/feature/db-access-boundary.md、持ち主の判断 D6)。 送る前に HTTP と同じ検証器で
 * 本文を確かめ、 サーバでも同じ検証をもう一度通す。
 *
 * 入力は HTTP と同じ JSON 本文を第一級にしている。 検証器を共有しないと「API では通るが
 * CLI では通らない」差が必ず生まれるうえ、日本語の title / body をシェル引数に直書きすると
 * 環境によって壊れるため、本文はファイル / stdin から渡せる形を正とする。
 */

export function option(args, name) {
  const index = args.indexOf(name);
  if (index === -1) return null;
  const value = args[index + 1];
  // 欠けた値の直後に別 option が来た場合、それを値として監査記録へ入れない。
  return value === undefined || value.startsWith("--") ? null : value;
}

async function readStdin(stream) {
  const chunks = [];
  for await (const chunk of stream) chunks.push(chunk);
  return Buffer.concat(chunks).toString("utf8");
}

// JSON 本文の入手経路。 `--json-file` が既定で、`--json-stdin` はパイプ用。
async function readJsonBody(args, stdin) {
  const path = option(args, "--json-file");
  if (path) return JSON.parse(readFileSync(path, "utf8"));
  if (args.includes("--json-stdin")) return JSON.parse(await readStdin(stdin));
  return null;
}

function submissionBody(args, jsonBody) {
  if (jsonBody) return jsonBody;
  const bodyFile = option(args, "--body-file");
  return {
    repository: option(args, "--repository"),
    title: option(args, "--title"),
    body: bodyFile ? readFileSync(bodyFile, "utf8") : "",
    author: option(args, "--author") ?? "local",
    head_ref: option(args, "--head-ref"),
    ...(option(args, "--base-ref") ? { base_ref: option(args, "--base-ref") } : {}),
    ...(option(args, "--session-id") ? { session_id: option(args, "--session-id") } : {}),
    ...(args.includes("--fast-lane") ? { fast_lane: true } : {}),
  };
}

// 番号から PR を引く。 サーバが一覧から番号を探し、 解析結果まで含めた全体を返す。
async function findByNumber(api, value) {
  const number = Number(value);
  if (!Number.isInteger(number)) throw new Error(`'${value}' is not a local PR number.`);
  try {
    return (await api.get(`/v1/local-prs/number/${number}`)).pullRequest;
  } catch (error) {
    if (error instanceof RevisorApiError && error.status === 404) {
      throw new Error(`Local PR #${number} was not found.`);
    }
    throw error;
  }
}

async function listPullRequests(api) {
  return (await api.get("/v1/local-prs", { query: { view: "full" } })).pullRequests ?? [];
}

async function listRepositories(api) {
  return (await api.get("/v1/repositories")).repositories ?? [];
}

const prPath = (pullRequest, action) =>
  `/v1/local-prs/${encodeURIComponent(pullRequest.id)}/${action}`;

function summarize(pullRequest) {
  return [
    `#${pullRequest.number}`,
    pullRequest.repository,
    `${pullRequest.status}/${pullRequest.checkStatus}`,
    pullRequest.title,
  ].join("  ");
}

export async function runLocalPrCommand(args, {
  env = process.env,
  stdin = process.stdin,
  stdout = process.stdout,
  // CLI は状態 DB を開かない。 読み書きはサーバの loopback API に頼む
  // (spec/feature/db-access-boundary.md)。
  createApi = () => createRevisorApiClient({ env }),
  inspectDivergence = inspectBaseDivergence,
} = {}) {
  const [scope, action, ...rest] = args;
  const json = args.includes("--json");
  const write = (value) => stdout.write(
    json ? `${JSON.stringify(value, null, 2)}\n` : `${value}\n`,
  );
  // 引数を取らないコマンド (`sweep` / `publish-pending`) は、直後に来るのが option
  // なので、 それを副コマンド名として引くと自分自身を見失う。
  const namedAction = action === undefined || action.startsWith("--") ? undefined : action;
  const command = namedAction === undefined ? scope : `${scope}:${namedAction}`;
  if (!LOCAL_COMMANDS.has(command)) return null;
  const api = createApi();

  if (scope === "pr" && action === "submit") {
    const body = submissionBody(args, await readJsonBody(args, stdin));
    // 送る前に同じ検証器で確かめる。 何を直せば通るかを、サーバへ届く前に言える。
    validatePullRequestSubmission(body);
    const { pullRequest } = await api.post("/v1/local-prs", body);
    write(json ? pullRequest : `Submitted ${summarize(pullRequest)}`);
    return 0;
  }
  if (scope === "pr" && action === "list") {
    const repository = option(args, "--repository");
    const pullRequests = (await listPullRequests(api))
      .filter((candidate) => !repository || candidate.repository === repository);
    write(json ? pullRequests : pullRequests.map(summarize).join("\n") || "(no local PRs)");
    return 0;
  }
  if (scope === "pr" && action === "show") {
    const pullRequest = await findByNumber(api, rest[0]);
    write(json ? pullRequest : summarize(pullRequest));
    return 0;
  }
  if (scope === "pr" && action === "retry") {
    const pullRequest = await findByNumber(api, rest[0]);
    const body = args.includes("--fast-lane") ? { fast_lane: true } : {};
    // 止まった審査の回復は人間の判断。 自動では殺さないので CLI 専用の経路で送る。
    const { pullRequest: queued } = await api.post(
      prPath(pullRequest, args.includes("--force") ? "force-retry" : "retry"),
      body,
    );
    write(json ? queued : `Re-queued ${summarize(queued)}`);
    return 0;
  }
  if (scope === "pr" && action === "fast-lane") {
    const pullRequest = await findByNumber(api, rest[0]);
    const sessionId = option(args, "--session-id");
    validateFastLanePromotion({ session_id: sessionId });
    const { pullRequest: promoted } = await api.post(
      prPath(pullRequest, "fast-lane"),
      sessionId ? { session_id: sessionId } : {},
    );
    write(json ? promoted : `Moved ${summarize(promoted)} to the fast lane`);
    return 0;
  }
  if (scope === "pr" && action === "close") {
    // サービス側でも弾くが、 CLI では「何を渡せば通るか」を先に言う方が早い。
    if (!String(option(args, "--reason") ?? "").trim()) {
      throw new Error("pr close requires --reason (it is what makes the withdrawal reviewable).");
    }
    const pullRequest = await findByNumber(api, rest[0]);
    const { pullRequest: closed } = await api.post(prPath(pullRequest, "close"), {
      reason: option(args, "--reason"),
    });
    write(json ? closed : `Closed ${summarize(closed)}`);
    return 0;
  }
  if (scope === "pr" && action === "merge") {
    const bypass = args.includes("--bypass");
    const reason = option(args, "--reason");
    if (bypass && !String(reason ?? "").trim()) {
      throw new Error("--bypass requires --reason (it is what makes the follow-up review possible).");
    }
    const pullRequest = await findByNumber(api, rest[0]);
    // 明示保留。 GitHub へは送らずローカルだけ終局させ、 送出は
    // `revisor publish-pending` へ回す。
    const deferPush = args.includes("--defer-push");
    // バイパスは CLI 専用の経路。 UI と Concordia はこの経路を呼ばない。
    const { pullRequest: merged } = await api.post(
      prPath(pullRequest, bypass ? "bypass-merge" : "merge"),
      {
        ...(bypass ? { reason } : {}),
        ...(deferPush ? { defer_push: true } : {}),
      },
      { timeoutMs: LONG_API_TIMEOUT_MS },
    );
    write(json
      ? merged
      : `${bypass ? "Bypass-merged" : "Merged"} ${summarize(merged)} (${merged.mergeCommitSha})`
        + (merged.publication === "deferred"
          ? " — GitHub publish は保留しました ('revisor publish-pending' で後送)"
          : ""));
    return 0;
  }
  // マージは済んだのに登録 checkout へ入らなかった PR の一覧。 記録が無ければ
  // 「merged なのに手元に無い」状態を誰も気づけない。
  if (scope === "pr" && action === "unsynced") {
    const repository = option(args, "--repository");
    const unsynced = (await listPullRequests(api))
      .filter((candidate) => candidate.checkoutSync
        && candidate.checkoutSync.state !== "in_sync")
      .filter((candidate) => !repository || candidate.repository === repository);
    write(json
      ? unsynced
      : unsynced.map((candidate) =>
        `${summarize(candidate)}  ${candidate.checkoutSync.state}: ${candidate.checkoutSync.detail}`,
      ).join("\n") || "(no merged PRs missing from their checkout)");
    return 0;
  }
  // バイパスで入った変更の後追いレビュー対象一覧。 印を付けただけで追えなければ、
  // 「後で見る」は必ず流れる。
  if (scope === "pr" && action === "bypassed") {
    const pending = (await listPullRequests(api))
      .filter((candidate) => candidate.bypassMerge
        && (args.includes("--all") || !candidate.bypassMerge.reviewedAfterRecovery));
    write(json
      ? pending
      : pending.map((candidate) =>
        `${summarize(candidate)}  bypass=${candidate.bypassMerge.at} 理由=${candidate.bypassMerge.reason}`,
      ).join("\n") || "(no bypass merges awaiting review)");
    return 0;
  }
  if (scope === "pr" && action === "bypass-reviewed") {
    const pullRequest = await findByNumber(api, rest[0]);
    if (!pullRequest.bypassMerge) throw new Error(`Local PR #${pullRequest.number} was not bypass-merged.`);
    const note = option(args, "--note");
    const { pullRequest: updated } = await api.post(
      prPath(pullRequest, "bypass-reviewed"),
      note ? { note } : {},
    );
    write(json ? updated : `Marked ${summarize(updated)} as reviewed after the bypass merge`);
    return 0;
  }
  if (scope === "repo" && action === "register") {
    const body = await readJsonBody(args, stdin);
    if (!body) throw new Error("repo register requires --json-file or --json-stdin.");
    const notify = option(args, "--notify");
    if (notify) body.notify = JSON.parse(notify);
    validateRepositoryRegistration(body);
    const { repository } = await api.post("/v1/repositories", body, { timeoutMs: LONG_API_TIMEOUT_MS });
    write(json ? repository : `Registered ${repository.repository} (${repository.rootPath})`);
    return 0;
  }
  if (scope === "repo" && action === "list") {
    const repositories = await listRepositories(api);
    write(json
      ? repositories
      : repositories.map((entry) =>
        `${entry.repository}  ${resolveRepositoryWorkflow(entry, env)}  ${entry.rootPath}`)
        .join("\n"));
    return 0;
  }
  // 審査は base の内容で判定するので、 登録 checkout が古いと「ドメインが無い」等の
  // 別の顔で PR が止まる。 止まってから辿るのをやめるため、 先に見えるようにする。
  // 登録の一覧だけをサーバから受け取り、 git の比較はこのプロセスで行う。
  if (scope === "repo" && action === "divergence") {
    const repository = option(args, "--repository");
    const targets = (await listRepositories(api))
      .filter((entry) => !repository || entry.repository === repository);
    const rows = [];
    for (const entry of targets) {
      const result = await inspectDivergence({
        rootPath: entry.rootPath,
        baseRef: entry.baseRef ?? "main",
      });
      rows[rows.length] = { repository: entry.repository, baseRef: entry.baseRef ?? "main", ...result };
    }
    // 既定は修正または確認が必要なものだけ。 --all で全件。
    const shown = args.includes("--all") ? rows : rows.filter((row) => needsAttention(row.state));
    write(json
      ? shown
      : shown.map((row) =>
        `${row.repository.padEnd(28)} ${row.state.padEnd(14)} 先行 ${String(row.ahead).padStart(3)} / 遅れ ${String(row.behind).padStart(3)}` +
        `${row.changedFiles === null ? "" : ` / 内容差 ${row.changedFiles}`}  ${row.detail}`)
        .join("\n") || "(no repository needs its base advanced)");
    return 0;
  }
  // 属性 1 つの変更。 登録本文を作り直させないために専用コマンドにしてある。
  if (scope === "repo" && action === "set-workflow") {
    const name = rest[0];
    if (!name) throw new Error("repo set-workflow requires <owner/name> <revisor|github>.");
    const workflow = assertRepositoryWorkflow(rest[1], "workflow");
    let updated;
    try {
      ({ repository: updated } = await api.patch(
        `/v1/repositories/${encodeURIComponent(name)}/workflow`,
        { workflow },
      ));
    } catch (error) {
      if (error instanceof RevisorApiError && error.status === 404) {
        throw new Error(`Repository '${name}' is not registered.`);
      }
      throw error;
    }
    write(json ? updated : `${updated.repository} now publishes with the ${workflow} workflow`);
    return 0;
  }
  if (scope === "queue" && action === "status") {
    const { reviewQueue: state } = await api.get("/v1/review-work");
    write(json
      ? state
      : `queued=${state.queued} running=${state.running} standard=${state.lanes?.standard ?? 0}`
        + ` fast=${state.lanes?.fast ?? 0} jobs=${state.jobs.length}`);
    return 0;
  }
  // 保留した publish の一括後送。 GitHub App が届くようになったものから送り、
  // まだ届かないものは残す。
  if (scope === "publish-pending" && namedAction === undefined) {
    const repository = option(args, "--repository");
    const { summary } = await api.post(
      "/v1/publish-pending",
      repository ? { repository } : {},
      { timeoutMs: LONG_API_TIMEOUT_MS },
    );
    write(json
      ? summary
      : [
        `pending=${summary.pending} published=${summary.published}`
        + ` skipped=${summary.skipped} failed=${summary.failed}`,
        ...summary.entries.map((entry) =>
          `${entry.status}  ${entry.repository}  `
          + `${entry.number === null ? "(no record)" : `#${entry.number}`}  `
          + `${entry.mergeCommitSha}${entry.reason ? `  ${entry.reason}` : ""}`),
      ].join("\n"));
    return 0;
  }
  if (scope === "sweep" && namedAction === undefined) {
    const { summary } = await api.post("/v1/sweep", {}, { timeoutMs: LONG_API_TIMEOUT_MS });
    write(json
      ? summary
      : `attempted=${summary.attempted} merged=${summary.merged} failed=${summary.failed}`);
    return 0;
  }
  return null;
}
