import { readPoolStatus, readStageProgress } from "./kvs/review-pool-status.mjs";
import { workerPresenceSeen } from "./kvs/worker-presence-key.mjs";
import { STAGE_QUEUE_LABELS } from "./review-stage-workers.mjs";
import { readWorkerState } from "./worker-state.mjs";

// サーバが UI へ返す審査の稼働 (`GET /v1/review-work`)。 サーバは審査を走らせないので、
// ワーカーが外へ出したものを読む。
//
// - 正本はこの PC のワーカーの状態ファイル (`worker-state.mjs`)。 走っている仕事の詳細まで持つ。
// - KVS を使う設定 (spec/feature/kvs-signals.md) で、状態ファイルが読めない・空のときは、
//   KVS の段階プールの数 (id・数・時刻だけ) を返す。 生きたワーカーの印が KVS に無ければ返さない。
// - 走っている job の PR ごとの段階の進みは KVS からだけ読む (KVS が無ければ空)。

/**
 * 段階プールの稼働を読む窓を作る。 `state()` は `{ queues }`、`progress(reviewQueue)` は
 * 走っている job の PR の id ごとの `{ stage, phase, at }`。
 */
export function createReviewWorkView({ jobsPath, kvs, readLocal = readWorkerState }) {
  return {
    async state() {
      const local = readLocal(jobsPath);
      if (local.queues.length > 0 || !kvs?.enabled) return local;
      if (await workerPresenceSeen(kvs) !== true) return local;
      return await readPoolStatus(kvs, { labels: STAGE_QUEUE_LABELS }) ?? local;
    },
    async progress(reviewQueue) {
      if (!kvs?.enabled) return {};
      const running = (reviewQueue?.jobs ?? [])
        .filter((job) => job.status === "running" && typeof job.localPrId === "string")
        .map((job) => job.localPrId);
      return readStageProgress(kvs, running);
    },
  };
}
