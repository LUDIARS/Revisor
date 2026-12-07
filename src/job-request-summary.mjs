// 終わった job の `request` を要約にする。
//
// 審査の入力 (登録テスト・作業ツリーのパス・PR 本文・前回の審査の参照) は、 走らせる
// ためにだけ要る。 終わった job は履歴と「同じ head の実行が既にある」判定にだけ使われ、
// 再審査は PR の記録から入力を作り直す (`local-pr-service` の `#requeue`)。 そこで終わった
// ときに、 履歴の表示と終局の通知 (`local-reporter`) が読む項目だけを残す。

const RETAINED_REQUEST_FIELDS = Object.freeze([
  "localPrId",
  "repository",
  "number",
  "headSha",
  "headRef",
  "headRepository",
  "baseRef",
  "baseSha",
  "reviewLane",
  "reviewMode",
  "verificationTargets",
  "reusedStages",
  "riskReassessment",
  "reviewedContentUnchanged",
  // 前回の審査は参照 (PR の id と試行の id) だけ。 中身は持たない。
  "previousReviewRef",
]);

/** 要約済みの印。 一回きりの掃除が同じ行を何度も書き直さないために使う。 */
export const SUMMARIZED_REQUEST_MARKER = "summarized";

export function isSummarizedRequest(request) {
  return request?.[SUMMARIZED_REQUEST_MARKER] === true;
}

export function summarizeSettledRequest(request) {
  if (!request || typeof request !== "object") return request;
  const summary = {};
  for (const field of RETAINED_REQUEST_FIELDS) {
    if (Object.hasOwn(request, field)) summary[field] = request[field];
  }
  summary[SUMMARIZED_REQUEST_MARKER] = true;
  return summary;
}
