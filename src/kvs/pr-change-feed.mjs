import { internalId } from "./kvs-schema.mjs";

// UI への変更通知をプロセスの外へ運ぶ (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-UI)。
//
// PR の記録を書いたプロセス (審査のワーカー) が `revisor:pr:changed` に PR の id だけを流す。
// サーバが受けて状態 DB から読み直し、今までと同じ形のイベントをプロセスの中の
// `PrEventStream` へ渡す (WebSocket の中身も今までと同じ)。 段階プールの稼働の変化
// (`revisor:work:changed`) は `review_work.updated` にする。
//
// KVS を使わないときは何も流れず、UI は今までどおり画面の定期の読み直しで追いつく。

/** PR の記録が変わったと流す (ワーカーの側)。 */
export async function announcePrChanged(kvs, pullRequestId) {
  if (!kvs?.enabled || !internalId(pullRequestId)) return false;
  return kvs.call(
    "pr-changed:publish",
    (port) => port.publish("prChanged", { pullRequestId, origin: kvs.origin }),
    false,
  ).then((sent) => sent !== false);
}

/**
 * サーバの側。 流れてきた変更を読み直して `publish` に渡す。 自分が流したもの (origin が同じ)
 * はプロセスの中で既に配っているので受け直さない。
 *
 * @param options.load      PR の id から記録を読む (無ければ null)
 * @param options.publish   `PrEventStream.publish`
 * @returns 購読をやめる関数
 */
export async function relayPrChanges(kvs, { load, publish, onError = () => {} }) {
  if (!kvs?.enabled) return () => {};
  const fromElsewhere = (message) => message.origin !== kvs.origin;
  const stopPr = await kvs.subscribe("prChanged", (message) => {
    if (!fromElsewhere(message)) return;
    Promise.resolve()
      .then(() => load(message.pullRequestId))
      .then((record) => {
        if (!record) return;
        publish({
          type: "pull_request.updated",
          pullRequestId: record.id,
          repository: record.repository,
          number: record.number,
          status: record.status,
          checkStatus: record.checkStatus,
          updatedAt: record.updatedAt,
        });
      })
      .catch(onError);
  });
  const stopWork = await kvs.subscribe("workChanged", (message) => {
    if (!fromElsewhere(message)) return;
    try {
      publish({ type: "review_work.updated" });
    } catch (error) {
      onError(error);
    }
  });
  return () => {
    stopPr();
    stopWork();
  };
}
