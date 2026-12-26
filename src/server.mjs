import { randomBytes } from "node:crypto";
import { createServer } from "node:http";
import { bearerToken, tokenMatches } from "./auth.mjs";
import { readAllowedHosts, readWorkflowToken } from "./config.mjs";
import {
  validateFastLanePromotion,
  validatePullRequestSubmission,
  validateRepositoryRegistration,
  repositoryNotify,
  validateReviewRetry,
} from "./local-contracts.mjs";
import { validateManualRelease } from "./release-contracts.mjs";
import { RevisorError } from "./errors.mjs";
import { isCrossSiteRequest, isLoopbackAddress, isLoopbackHost } from "./host-policy.mjs";
import { PrEventStream } from "./pr-event-stream.mjs";
import { attachPrWebSocket } from "./pr-websocket.mjs";
import { PullRequestDiffService } from "./pull-request-diff-service.mjs";
import {
  formatRepositoryAccessFailure,
  inspectRegisteredRepositories,
  unreachableRepositories,
} from "./repository-access.mjs";
import { ReleaseService } from "./release-service.mjs";
import { publishPendingPublications } from "./publish-pending.mjs";
import { PushHandoffStore } from "./push-handoff-store.mjs";
import { cliApiRequiresTokenForRead, createCliApiHandler, isCliApi } from "./server-cli-api.mjs";
import { validateMergeOptions } from "./server-cli-contracts.mjs";
import { collectRepositoryChanges } from "./repository-changes.mjs";
import { git } from "./workspace.mjs";
import { collectServiceVersions } from "./service-version.mjs";
import { listLocalReleaseTags } from "./git-publication.mjs";
import { createReviewContext } from "./review-context.mjs";
import {
  createUiRequestHandler,
  readJsonBody,
  sendJson,
  sendSerializedJson,
} from "./ui-server.mjs";
import { LIST_STATES, ListResponseCache, parseListIncludes, renderListResponse } from "./pr-list-cache.mjs";
import { ensureReviewWorker } from "./worker-spawn.mjs";
import { createReviewWorkView } from "./review-work-state.mjs";
import { relayPrChanges } from "./kvs/pr-change-feed.mjs";
import { openRevisorKvs } from "./kvs/revisor-kvs.mjs";
import { startRetentionSchedule } from "./retention/retention-schedule.mjs";
import { startDualWriteCompareSchedule } from "./dual-write/compare-schedule.mjs";
import { handleQuizRequest, isQuizPath } from "./quiz-http.mjs";
import { QuizService } from "./quiz-service.mjs";
import { QuizStore, resolveQuizDbPath } from "./quiz-store.mjs";

function isLocalApi(pathname) {
  return pathname === "/v1/repositories"
    || /^\/v1\/repositories\/[^/]+\/changes$/.test(pathname)
    || /^\/v1\/repositories\/[^/]+\/(?:releases|release-state|notify)$/.test(pathname)
    || pathname === "/v1/local-prs"
    || pathname.startsWith("/v1/local-prs/")
    || pathname === "/v1/test-workflow"
    || pathname === "/v1/review-work"
    || pathname === "/v1/service-versions"
    || isCliApi(pathname)
    || isQuizPath(pathname, "/v1/quizzes");
}

async function registeredRepository(localPrService, identifier) {
  const repositories = await localPrService.store?.listRepositories?.() ?? [];
  return repositories.find((entry) => entry.id === identifier || entry.repository === identifier)
    ?? await localPrService.getRepository?.(identifier)
    ?? null;
}

function releaseConflict(error) {
  return error instanceof RevisorError
    || /Version changed|uninitialized|checked out|must be committed|not managed/.test(
      error instanceof Error ? error.message : "",
    );
}

export function createRequestHandler({
  env = process.env,
  cwd = process.cwd(),
  sessionToken,
  queue,
  reviewWorkers = null,
  pullRequestDiffs = null,
  localPrService,
  releaseService,
  // CLI・hook のための API (server-cli-api.mjs) が使う。 状態 DB に触るのはサーバだけなので、
  // 以前 CLI が自分で行っていた後送と push handoff の台帳もここから行う。
  publishPending = async () => {
    throw new Error("Publishing pending merges is not available on this server.");
  },
  pushHandoffLedger = async () => {
    throw new Error("The push handoff ledger is not available on this server.");
  },
  quizService = null,
}) {
  const listBody = new ListResponseCache();
  const cliApi = createCliApiHandler({ localPrService, publishPending, pushHandoffLedger });
  const ui = createUiRequestHandler({
    env,
    sessionToken,
    queue,
    reviewWorkers,
    pullRequestDiffs,
    localPrService,
    releaseService,
    quizService,
  });
  return async (request, response) => {
    const host = request.headers.host ?? "127.0.0.1";
    const url = new URL(request.url ?? "/", `http://${host}`);
    if (!isLocalApi(url.pathname)) {
      await ui(request, response);
      return;
    }
    if (!isLoopbackAddress(request.socket?.remoteAddress)) {
      sendJson(response, 403, { error: "Loopback client required." });
      return;
    }
    // 読み取り (GET) は loopback 限定だけで通す。 変更系 (PR 提出・マージ・retry・
    // リポ登録) は従来どおり token を要求する。
    //
    // 一律 token にすると、 一覧を読むだけの同一マシン上のサービス (Concordia の
    // Test Forum 同期・PRs ページ) まで秘密の配布が要り、 その配布経路の不在だけで
    // 機能が止まる。 一方 token が本当に効くのはマージのような破壊的操作なので、
    // そちらには残す。
    //
    // 接続元アドレスに加えて Host も loopback を要求するのは DNS rebinding 対策。
    // 攻撃者のページが自ドメインを 127.0.0.1 に向ければ、 接続元は loopback かつ
    // ブラウザから見て same-origin になり、 CORS ヘッダが無くても本文が読める。
    // Host が 127.0.0.1 / localhost でない読み取りは、 従来どおり token を要求する。
    // ブラウザの別サイトのページから出た読み取りも同じ。
    const tokenFreeRead = request.method === "GET" && isLoopbackHost(host)
      && !isCrossSiteRequest(request.headers)
      && !cliApiRequiresTokenForRead(url.pathname);
    if (!tokenFreeRead) {
      let expected;
      try {
        expected = readWorkflowToken(env);
      } catch {
        sendJson(response, 503, { error: "Revisor is not configured." });
        return;
      }
      const supplied = bearerToken(request.headers.authorization)
        ?? request.headers["x-pr-gate-token"];
      if (!tokenMatches(expected, supplied)) {
        sendJson(response, 401, { error: "unauthorized" });
        return;
      }
    }
    try {
      if (await cliApi(request, response, url)) return;
      if (await handleQuizRequest({
        request, response, url, prefix: "/v1/quizzes", quizService, sendJson, readJsonBody,
      })) return;
      if (request.method === "POST" && url.pathname === "/v1/repositories") {
        const repository = await localPrService.registerRepository(
          validateRepositoryRegistration(await readJsonBody(request)),
        );
        sendJson(response, 201, { repository });
        return;
      }
      if (request.method === "GET" && url.pathname === "/v1/repositories") {
        sendJson(response, 200, { repositories: await localPrService.listRepositories() });
        return;
      }
      const changes = /^\/v1\/repositories\/([^/]+)\/changes$/.exec(url.pathname);
      if (request.method === "GET" && changes) {
        const id = decodeURIComponent(changes[1]);
        const repository = await registeredRepository(localPrService, id);
        if (!repository) {
          sendJson(response, 404, { error: "Repository not found." });
          return;
        }
        const body = await collectRepositoryChanges({
          repository,
          from: url.searchParams.get("from"),
          to: url.searchParams.get("to"),
          store: localPrService.store,
          runGit: git,
          listTags: listLocalReleaseTags,
        });
        sendJson(response, 200, body);
        return;
      }
      const state = /^\/v1\/repositories\/([^/]+)\/release-state$/.exec(url.pathname);
      if (request.method === "GET" && state) {
        const repository = await registeredRepository(localPrService, decodeURIComponent(state[1]));
        if (!repository) {
          sendJson(response, 404, { error: "Repository not found." });
          return;
        }
        sendJson(response, 200, {
          releaseState: await releaseService.releaseState(repository.repository),
        });
        return;
      }
      const release = /^\/v1\/repositories\/([^/]+)\/releases$/.exec(url.pathname);
      const notify = /^\/v1\/repositories\/([^/]+)\/notify$/.exec(url.pathname);
      if (request.method === "PATCH" && notify) {
        const repository = await registeredRepository(localPrService, decodeURIComponent(notify[1]));
        if (!repository) { sendJson(response, 404, { error: "Repository not found." }); return; }
        const body = await readJsonBody(request);
        const updated = await localPrService.updateRepositoryNotify(
          repository.repository,
          repositoryNotify(body.notify),
        );
        sendJson(response, 200, { repository: updated });
        return;
      }
      if (request.method === "POST" && release) {
        const repository = await registeredRepository(localPrService, decodeURIComponent(release[1]));
        if (!repository) {
          sendJson(response, 404, { error: "Repository not found." });
          return;
        }
        try {
          sendJson(response, 200, {
            release: await releaseService.release(
              repository.repository,
              validateManualRelease(await readJsonBody(request)),
            ),
          });
        } catch (error) {
          sendJson(response, releaseConflict(error) ? 409 : 400, {
            error: error instanceof Error ? error.message : "Release failed.",
          });
        }
        return;
      }
      if (request.method === "POST" && url.pathname === "/v1/local-prs") {
        const pullRequest = await localPrService.submitPullRequest(
          validatePullRequestSubmission(await readJsonBody(request)),
        );
        sendJson(response, 202, { pullRequest });
        return;
      }
      if (request.method === "GET" && url.pathname === "/v1/local-prs") {
        const view = url.searchParams.get("view") ?? "full";
        const state = url.searchParams.get("state") ?? "all";
        const includes = parseListIncludes(url.searchParams.getAll("include"));
        if ((view !== "full" && view !== "summary") || !LIST_STATES.has(state) || !includes) {
          sendJson(response, 400, {
            error: "view must be full|summary, state must be open|merged|closed|all, and include must be reviewReport.",
          });
          return;
        }
        const { includeReviewReport } = includes;
        const pullRequests = await localPrService.listPullRequests();
        sendSerializedJson(response, 200, await listBody.render(
          pullRequests,
          view + "|" + state + "|" + (includeReviewReport ? "reviewReport" : ""),
          () => renderListResponse(pullRequests, {
            view,
            state,
            includeReviewReport,
            readReviewReports: async (ids) => await localPrService.readReviewReports?.(ids) ?? new Map(),
          }),
        ));
        return;
      }
      if (request.method === "GET" && url.pathname === "/v1/test-workflow") {
        sendJson(response, 200, { products: await localPrService.testWorkflowProducts() });
        return;
      }
      // 版は「いま何が走っているか」の問い合わせなので読み取り (GET) だけ。 service を
      // 1 つも指定しない呼び出しは 400 — 既定で全サービスを舐めさせない。
      if (request.method === "GET" && url.pathname === "/v1/service-versions") {
        let versions;
        try {
          versions = await collectServiceVersions(url.searchParams.getAll("service"), {
            cwd,
            repositories: await localPrService.store?.listRepositories?.() ?? [],
            releaseState: (repository) => releaseService.releaseState(repository),
          });
        } catch (error) {
          sendJson(response, 400, {
            error: error instanceof Error ? error.message : "Service versions are unavailable.",
          });
          return;
        }
        sendJson(response, 200, { versions });
        return;
      }
      if (request.method === "GET" && url.pathname === "/v1/review-work") {
        const reviewQueue = await queue.state();
        sendJson(response, 200, {
          reviewQueue,
          workers: await reviewWorkers?.state() ?? { queues: [] },
          // PR ごとの段階の進み (KVS を使うときだけ。 spec/feature/kvs-signals.md)。
          progress: await reviewWorkers?.progress?.(reviewQueue) ?? {},
        });
        return;
      }
      const merge = /^\/v1\/local-prs\/([^/]+)\/merge$/.exec(url.pathname);
      if (request.method === "POST" && merge) {
        // 本文は任意。 CLI の `--defer-push` だけが defer_push を送る。
        const { deferPush } = validateMergeOptions(await readJsonBody(request, { optional: true }));
        const pullRequest = await localPrService.mergePullRequest(
          decodeURIComponent(merge[1]),
          ...(deferPush ? [{ deferPush: true }] : []),
        );
        sendJson(response, 200, { pullRequest });
        return;
      }
      const close = /^\/v1\/local-prs\/([^/]+)\/close$/.exec(url.pathname);
      if (request.method === "POST" && close) {
        const body = await readJsonBody(request).catch(() => null);
        const pullRequest = await localPrService.closePullRequest(
          decodeURIComponent(close[1]),
          { reason: typeof body?.reason === "string" ? body.reason : null },
        );
        sendJson(response, 200, { pullRequest });
        return;
      }
      const retry = /^\/v1\/local-prs\/([^/]+)\/retry$/.exec(url.pathname);
      if (request.method === "POST" && retry) {
        const body = await readJsonBody(request, { optional: true });
        const retryOptions = validateReviewRetry(body);
        // Session routing comes from the authenticated workflow caller.
        if (body?.session_id != null) {
          retryOptions.noticeSessionId = validateFastLanePromotion(body).sessionId;
        }
        const pullRequest = await localPrService.retryPullRequest(
          decodeURIComponent(retry[1]),
          retryOptions,
        );
        sendJson(response, 202, { pullRequest });
        return;
      }
      const fastLane = /^\/v1\/local-prs\/([^/]+)\/fast-lane$/.exec(url.pathname);
      if (request.method === "POST" && fastLane) {
        const promotion = validateFastLanePromotion(
          await readJsonBody(request, { optional: true }),
        );
        const pullRequest = await localPrService.promotePullRequest(
          decodeURIComponent(fastLane[1]),
          promotion,
        );
        sendJson(response, 200, { pullRequest });
        return;
      }
      const detail = /^\/v1\/local-prs\/([^/]+)$/.exec(url.pathname);
      if (request.method === "GET" && detail) {
        const pullRequest = await localPrService.getPullRequest(decodeURIComponent(detail[1]));
        sendJson(
          response,
          pullRequest ? 200 : 404,
          pullRequest ? { pullRequest } : { error: "Local PR not found." },
        );
        return;
      }
      sendJson(response, 404, { error: "Not found." });
    } catch (error) {
      sendJson(response, 400, {
        error: error instanceof Error ? error.message : "Request failed.",
      });
    }
  };
}

export async function startRevisor({
  env = process.env,
  port,
  cwd = process.cwd(),
  createPullRequestDiffService = (options) => new PullRequestDiffService(options),
  stateStore,
  createReleaseService = (options) => new ReleaseService(options),
  // 保存期間の掃除の時計 (spec/feature/state-retention.md)。 null で止める (テスト用)。
  createRetentionSchedule = startRetentionSchedule,
  // 二重書きの毎晩の比較 (spec/feature/state-db-dual-write.md)。 二重書きを設定したときだけ。 null で止める。
  createDualWriteCompareSchedule = startDualWriteCompareSchedule,
  // KVS (spec/feature/kvs-signals.md)。 既定は env の設定どおりで、設定が無ければ使わない。
  openKvs = () => openRevisorKvs({ env }),
} = {}) {
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error("Revisor port must be an integer from 1 to 65535.");
  }
  const eventStream = new PrEventStream();
  const kvs = await openKvs();
  // サーバは審査を実行しない。 UI と読み書き API を提供し、投入されたキューは短命ワーカー
  // (`revisor run-worker`) が空にする。 これで審査の進行がサーバの生存に依存しなくなり、
  // サーバを落としたまま CLI だけで運用できる。
  const context = createReviewContext({
    cwd,
    env,
    onEvent: eventStream.publish,
    stateStore,
    kvs,
    onWorkerError: (error) => process.stderr.write(
      `Revisor could not start a review worker: ${error.message}\n`,
    ),
  });
  const { settings, store, queue, localPrService } = context;
  // 段階ワーカーのプールは審査を実行するプロセス (短命ワーカー) が持つ。 サーバ側は
  // その状態をメモリでは知り得ないので、 ワーカーが書いた状態ファイル (KVS を使うときは
  // KVS の数も) を読んで返す。 読み取り専用の窓であり、 サーバがプールを所有するわけではない
  // (close も持たない)。
  const reviewWorkers = createReviewWorkView({ jobsPath: context.jobs.path, kvs });
  // ワーカーが書いた PR の変化を KVS から受けて、 UI へ同じ形のイベントで配る。
  const stopRelay = await relayPrChanges(kvs, {
    load: (id) => store.getPullRequest(id),
    publish: eventStream.publish,
  });
  const releaseKvs = async () => {
    stopRelay();
    await kvs.close();
  };
  const releaseService = createReleaseService({
    store,
    env,
    publicationCoordinator: context.publicationCoordinator,
  });
  const pullRequestDiffs = createPullRequestDiffService({
    getPullRequest: (id) => localPrService.getPullRequest(id),
    getRepository: (repository) => localPrService.getRepository(repository),
  });
  // push handoff の台帳は使うときに開く。 開くのは 1 回で、サーバを閉じるときに閉じる。
  let handoffLedger = null;
  const pushHandoffLedger = () => {
    handoffLedger ??= PushHandoffStore.open(store.path, { database: store.database }).catch((error) => {
      handoffLedger = null;
      throw error;
    });
    return handoffLedger;
  };
  // クイズは審査と別の DB に置く。 生成は補助モデルで、 サーバプロセス内で非同期に走る。
  const quizService = new QuizService({
    store: new QuizStore({ path: resolveQuizDbPath(env) }),
    listRepositories: () => store.listRepositories(),
    getRepository: (repository) => localPrService.getRepository(repository),
    listPullRequests: () => store.listPullRequests(),
    log: (event, fields) => process.stderr.write(`Revisor quiz ${event}: ${JSON.stringify(fields)}\n`),
  });
  const sessionToken = randomBytes(24).toString("base64url");
  const server = createServer(createRequestHandler({
    env,
    cwd,
    sessionToken,
    queue,
    reviewWorkers,
    pullRequestDiffs,
    localPrService,
    releaseService,
    publishPending: ({ repository }) => publishPendingPublications({
      store,
      statePath: store.path,
      repository,
      env,
      publicationCoordinator: context.publicationCoordinator,
    }),
    pushHandoffLedger,
    quizService,
  }));
  const prWebSocket = attachPrWebSocket({
    server,
    eventStream,
    sessionToken,
    allowedHosts: () => readAllowedHosts(env),
  });
  try {
    await new Promise((resolve, reject) => {
      const onError = (error) => reject(error);
      server.once("error", onError);
      server.listen(port, "127.0.0.1", () => {
        server.off("error", onError);
        resolve();
      });
    });
  } catch (error) {
    prWebSocket.close();
    await reviewWorkers?.close?.();
    await releaseKvs();
    throw error;
  }
  const address = server.address();
  if (!address || typeof address === "string") {
    prWebSocket.close();
    await reviewWorkers?.close?.();
    server.close();
    await releaseKvs();
    throw new Error("Could not resolve the Revisor address.");
  }
  // 中断された審査の拾い直しも、 base が進んでマージ可能になった Test OK の回収も、
  // ワーカーが起動時と終了時に行う。 サーバ起動時の一括再投入と 60 秒周期タイマーは、
  // どちらもサーバの生存に依存する仕掛けなので置かない。 ここでは「積み残しがあるなら
  // ワーカーを起こす」だけにする。
  const wake = await ensureReviewWorker({ jobsPath: context.jobs.path, cwd, env })
    .catch((error) => ({ started: false, reason: error.message }));
  if (!wake.started && wake.reason) {
    process.stdout.write(`Revisor did not start a review worker: ${wake.reason}\n`);
  }
  // 読めない登録 checkout は、 これまで「その repo のマージを試みた瞬間」に初めて
  // 失敗として現れた (所有者汚染はマージ直前の clone で落ちる)。 起動時に全件を
  // 名指しで出しておく。 確認そのものが失敗しても起動は止めない。
  try {
    const access = await inspectRegisteredRepositories(await store.listRepositories());
    for (const failure of unreachableRepositories(access)) {
      process.stderr.write(
        `Revisor cannot read a registered checkout: ${formatRepositoryAccessFailure(failure)}\n`,
      );
    }
  } catch (error) {
    process.stderr.write(
      `Revisor could not check registered checkouts: ${
        error instanceof Error ? error.message : String(error)
      }\n`,
    );
  }

  // 保存期間の掃除は DB の持ち主のサーバが持つ。 実体の DB を持たない差し替えの store では走らせない。
  const retention = createRetentionSchedule && store?.database
    ? createRetentionSchedule({ path: store.path, database: store.database, jobsPath: context.jobs.path })
    : null;
  const dualWriteCompare = createDualWriteCompareSchedule && store?.database?.kind === "dual"
    ? createDualWriteCompareSchedule({ path: store.path, database: store.database })
    : null;

  return {
    url: `http://127.0.0.1:${address.port}/`,
    queue,
    reviewWorkers,
    pullRequestDiffs,
    store,
    eventStream,
    localPrService,
    releaseService,
    workerCount: settings.workerCount,
    retention,
    dualWriteCompare,
    close: async () => {
      await retention?.stop();
      await dualWriteCompare?.stop();
      prWebSocket.close();
      await new Promise((resolve, reject) => {
        server.close((error) => error ? reject(error) : resolve());
      });
      const ledger = await handoffLedger?.catch(() => null);
      await ledger?.close();
      await releaseKvs();
    },
  };
}
