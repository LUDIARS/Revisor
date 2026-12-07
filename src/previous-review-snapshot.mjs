// 再検証 (`runPartialVerification`) に渡す「前回の審査」の写し。
//
// 以前は PR の記録を丸ごと渡していた。 その記録には審査レポート本文 (`reviewReport`、
// 1 件平均 3.4 MB) とイベントの履歴まで入り、 job の request に埋まったまま残っていた。
// 再検証が読むのは、 段階ごとの通過と、 引き継ぐ段階の成果だけなので、 それだけを写す。
// 再検証が新しい項目を読むようになったら、 ここに足す (足し忘れは再検証の
// 「前回の結果が無い」という明示的な失敗になる)。

const SNAPSHOT_FIELDS = Object.freeze([
  // 参照に使う: PR の id と、 前回の審査の試行 (= そのときの job の id)。
  "id",
  "jobId",
  "headSha",
  // 段階の通過と審査済みの head (`reviewedHeadShaOf`、 `stageProgressRecord`)。
  "reviewedHeadSha",
  "reviewStages",
  "intentReviewCompleted",
  // 引き継ぐ段階の成果。
  "anatomia",
  "ci",
  "leakage",
  "security",
  "reviewer",
  "reviewerOutput",
  "antipatterns",
  "runtimeVerification",
]);

/** PR の記録から、 再検証が読む項目だけを写す。 記録が無ければ null。 */
export function previousReviewSnapshot(pullRequest) {
  if (!pullRequest || typeof pullRequest !== "object") return null;
  const snapshot = {};
  for (const field of SNAPSHOT_FIELDS) {
    if (Object.hasOwn(pullRequest, field)) snapshot[field] = pullRequest[field];
  }
  return snapshot;
}
