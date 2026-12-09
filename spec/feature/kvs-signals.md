# KVS の合図・presence・進捗・UI への通知と、審査キューの行の lock

状態 DB の移行計画 (SQLite から Postgres と KVS へ) の R-6 にあたる。KVS は Excubitor の `garnet-app`
(Garnet。メモリだけで動き、止めれば中身が消える) を使う。**KVS は速さと通知のためだけにあり、正しさは
状態 DB (SQLite / Postgres) が持つ。** KVS が無くても、落ちていても、Revisor は今までどおり動く。

関連: `postgres-state-db.md` (状態 DB の Postgres 実装)、`state-retention.md` (保存期間)、
`db-access-boundary.md` (接続 URL の受け渡し)。

## SPEC-KVS-SIGNALS-INVENTORY: 今のイベントと状態の棚卸し

R-6 の前の時点で、プロセスの外へ出る・プロセスの間で渡るイベントと状態を挙げ、KVS へ出すかを決めた。
KVS へ出すものは「中身」の列の項目だけ (`src/kvs/kvs-schema.mjs` の許可リスト)。

| もの | 今の置き場・経路 | 中身 (今) | KVS へ | KVS に置く中身 |
|---|---|---|---|---|
| PR の変化のイベント `pull_request.created` / `pull_request.updated` | `LocalPrStore.emitPullRequest` → プロセスの中の `PrEventStream` → WebSocket `/v1/pr-events`。サーバのプロセスで書いたものだけが届き、ワーカーが書いた変化は UI の定期の読み直しまで届かなかった | PR の id・リポジトリ名・番号・状態・検査の状態・時刻 | 出す (`revisor:pr:changed`) | PR の id とプロセスの印だけ。サーバが状態 DB から読み直して、今までと同じ形のイベントを配る |
| `review_work.updated` | UI (`ui-pr-events.mjs`) が受けて読み直すが、出す所が無かった | 種類だけ | 出す (`revisor:work:changed`) | プロセスの印だけ |
| 審査キュー (`jobs`) | 状態 DB | 審査の入力一式 (PR の本文・作業ツリーのパスを含む) | 出さない (正本は状態 DB) | — |
| 「仕事が来た」 | 無し (ワーカーが 250 ms ごとに `jobs.state()` を読む) | — | 出す (`revisor:jobs:wake`) | レーン (`standard`/`fast`) とプロセスの印 |
| ワーカーの presence | ファイルの lock `<錨>.worker` (pid 入り) | pid | 出す (`revisor:worker:presence`)。ファイルの lock はそのまま残す | 起動ごとの乱数 |
| 段階プールの稼働 | ファイル `<錨>.workers.json` (ワーカーが書き、サーバが読む) | 段階ごとの数と、走っている仕事 (リポジトリ名・番号・PR の id・ワーカーの名前・時刻) | 数と時刻だけ出す (`revisor:worker:pool`)。ファイルはそのまま残す | 段階の id ごとの configured / fastLaneReserved / idle / running / queued と時刻 |
| 審査の段階の進み | PR の記録の `reviewStages` と審査レポート (状態 DB) | 段階・head SHA・時刻・CI の結果 | 段階と局面だけ出す (`revisor:review:progress:<PR の id>`)。正本は状態 DB のまま | 段階名・局面 (`started`/`completed`/`ci_started`/`ci_result`)・時刻 |
| 段階ワーカーとの IPC (`run`・`progress`・`result`・`error`・`ready`) | 子プロセスの IPC | 審査の入力と結果 (本文・diff を含む) | 出さない | — |
| PR 一覧の版 (`meta.pr_list_revision`) と `PrListCache` | 状態 DB の trigger とプロセスの中のキャッシュ | 数 | 出さない (一覧の再読込は `pr:changed` で足りる) | — |
| publication lock (`<錨>.publication`) | ファイルの lock | pid | 出さない (この PC の git の作業を守る lock で、KVS が消えると二重に走る) | — |
| push handoff の台帳 | 状態 DB | 承認の記録 | 出さない (正本) | — |
| Concordia・Discord・Slack への通知 | HTTP | PR の題・本文の要約など | 出さない | — |
| サービスのログ・ワーカーのログ | ファイル | 診断の文 | 出さない | — |
| 保存期間の掃除の時計・キュー確認の間隔 | プロセスの中 | — | 出さない | — |
| UI の session token | プロセスの中 | 乱数 | 出さない | — |

KVS に置かないもの (設計 §2.1 の 3、§4.2): 人の発言・プロンプト・審査の本文・diff・リポジトリ名・人の
platform ID。Revisor が KVS に置く ID は PR の内部 ID (UUID) だけで、人の ID は置かないので HMAC は使わない。

## SPEC-KVS-SIGNALS-TARGET: 使うかどうか

`src/kvs/kvs-target.mjs` の `resolveKvsTarget(env)` が決める。

| `REVISOR_KVS` | 動き |
|---|---|
| 無し / `off` | 使わない (既定)。今までどおりの動き |
| `on` | `REVISOR_KVS_URL` の KVS を使う。URL が無ければ起動を断る |
| それ以外 | 設定の誤りとして断る |

- URL (`REVISOR_KVS_URL`) を置いただけでは使わない。切り替え (移行の段階 F) で `REVISOR_KVS=on` を置く。
- URL は `KvsTarget` の中に閉じ、`toJSON` や文字列化で出ない。受け渡しは `db-access-boundary.md` の
  SPEC-DB-ACCESS-BOUNDARY-CREDENTIALS (サーバとワーカーだけが持つ)。`REVISOR_KVS` の印も、審査の中の
  登録テストには渡さない (`withoutDbAccess`)。
- driver (ioredis) は `src/kvs/kvs-connection.mjs` だけが読み込む。KVS を使わなければ読み込まれない。
  Garnet は `INFO` を断るので `enableReadyCheck: false`。落ちている間にコマンドを溜めない
  (`enableOfflineQueue: false`、1 回の再送、2 秒で打ち切り)。接続し直す間隔は最大 5 秒。
  誤りの文 (URL を含みうる) は捨て、状態だけを受ける。

## SPEC-KVS-SIGNALS-PORT: KVS へ出す唯一の口

`src/kvs/kvs-port.mjs` の `createKvsPort`。生のコマンドは外へ出さない。

- キーと通り道は接頭辞の下にだけ置く。本番は `revisor:` で、ほかに受け付けるのは `@ludiars/test-db` の
  `createKeyPrefix` が作る `test:...:` だけ (Garnet の ACL はキーのパターンを持たないので、口で守る)。
  テストは道具の接頭辞を `prefix` に渡して差し替える。接頭辞は接続する前に確かめる。
- 書けるのは `src/kvs/kvs-schema.mjs` の許可リストの種類だけ。
  - キーの書き込みは TTL が要る。種類ごとの下限と上限の外、TTL の無い書き込みは断る。TTL を付けない
    書き込みの操作は口に無い。hash は中身の入れ替えと TTL を 1 つの `MULTI` で送る (Lua は使わない)。
  - 種類に無い項目、形の合わない値 (時刻・数・UUID・決まった語・16 進の印)、内部 ID でない id は断る。
  - 断るときは `KvsSchemaError` を投げ、KVS には何も送らない。
- 読むときも許可した項目と形のものだけを返す。購読で受けたメッセージも許可リストを通し、合わないものは捨てる。

| 種類 | キー / 通り道 (接頭辞の後ろ) | 形 | TTL |
|---|---|---|---|
| `workerPresence` | `worker:presence` | 文字列 (16 進の印) | 10〜60 秒 (使うのは 30 秒) |
| `workerPool` | `worker:pool` | hash (`<段階の id>.<数の名前>`・`updatedAt`) | 10〜120 秒 (使うのは 60 秒) |
| `reviewProgress` | `review:progress:<PR の id>` | hash (`stage`・`phase`・`at`) | 10〜120 秒 (使うのは 60 秒) |
| `jobsWake` | `jobs:wake` | pub/sub (`origin`、任意で `lane`) | — |
| `prChanged` | `pr:changed` | pub/sub (`pullRequestId`・`origin`) | — |
| `workChanged` | `work:changed` | pub/sub (`origin`) | — |

## SPEC-KVS-SIGNALS-FAILURE: KVS が無い・落ちているとき

`src/kvs/revisor-kvs.mjs`。KVS の操作の失敗は呼ぶ側へ投げない。

- 使わない設定では、どの操作も何もしない口 (`NO_KVS`) を返す。
- 接続が無い・落ちた・コマンドが失敗した: 既定の値を返して、落ちたとき (`kvs_unavailable`) と戻ったとき
  (`kvs_restored`) だけを記録する。呼ぶ側は KVS が無いときの動きに戻る:

| 仕組み | KVS が使えるとき | 使えないとき |
|---|---|---|
| 仕事の取り出し | 合図ですぐ、合図が来なくても 30 秒ごとに確認 | 250 ms ごとに確認 (今までどおり) |
| ワーカーを起こすか | この PC のファイルの lock (変えない) | 同じ |
| 同じ job を二度走らせない | 状態 DB の取り出し (Postgres は `SKIP LOCKED`) | 同じ |
| 段階プールの稼働の表示 | 状態ファイル。読めない・空なら KVS の数 | 状態ファイルだけ |
| PR ごとの段階の進み | KVS から一覧に添える | 添えない (PR の記録の `reviewStages` は今までどおり) |
| UI の再読込 | ワーカーの書き込みも WebSocket ですぐ | サーバの書き込みだけ WebSocket、残りは画面の定期の読み直し |

- 許可リストに合わない書き込みはコードの誤り。KVS には送らず、`kvs_write_rejected` を error で記録する
  (理由の文は種類と項目の名前だけで、値は書かない)。
- 購読は SUBSCRIBE の完了を待たない。届かなかった購読は、購読の接続がつながったときに送り直す。
- KVS (`garnet-app`) が再起動して中身が消えても、presence は次の延長で、段階プールの稼働は次の書き込みか
  20 秒ごとの書き直しで戻る。取りこぼした合図は確認の間隔で拾う。

## SPEC-KVS-SIGNALS-WAKE: 仕事の合図

- 投入 (`PersistentPrReviewQueue.submit`) と fast lane への昇格 (`promote`) で、job が `queued` なら
  `revisor:jobs:wake` を流してからワーカーを起こす (`src/kvs/job-wake.mjs`)。
- ワーカーの drain (`drainReviewJobs`) は、合図を受けている間は確認の間隔を 30 秒にし、合図が来たらすぐ確認する。
  合図を受けていない間 (購読の接続が切れている) は 250 ms に戻る。待ちの時計は抜けるたびに外す。

## SPEC-KVS-SIGNALS-PRESENCE: ワーカーの presence

`src/kvs/worker-presence-key.mjs`。ワーカーがファイルの lock を取れたら、`SET worker:presence <印> NX PX 30000`
で印を置き、10 秒ごとに延ばす (自分の印のときだけ。消えていたら置き直す)。終わるときに自分の印なら消す。

- 排他ではない。同じ job を二度走らせないのは状態 DB の取り出し。
- ワーカーを起こすかは、この PC のファイルの lock で決める (変えない)。落ちたワーカーの印は最長 30 秒残るので、
  それを見て起こさないと、その間の投入が誰にも拾われないため。
- サーバは、KVS の段階プールの稼働を返す前に印を確かめる (印が無ければ返さない)。

## SPEC-KVS-SIGNALS-PROGRESS: 段階プールの稼働と段階の進み

`src/kvs/review-pool-status.mjs`。

- ワーカーは段階プールの状態が変わるたびに `worker:pool` を書き直し (TTL 60 秒、20 秒ごとにも書き直す)、
  `revisor:work:changed` を 1 秒に 1 回まで流す。終わるときに消して、もう一度流す。
- 審査の段階の開始・通過、登録テストの開始・結果で、`review:progress:<PR の id>` を書く (TTL 60 秒)。
- サーバの `GET /v1/review-work` は `progress` に、走っている job の PR の id ごとの段階の進みを添える
  (KVS を使わなければ空)。UI は審査の一覧の項目に段階を出す。走っている仕事の詳細 (リポジトリ名など) は
  この PC の状態ファイルにだけあり、KVS には置かない。

## SPEC-KVS-SIGNALS-UI: UI への変更通知

`src/kvs/pr-change-feed.mjs`。

- ワーカーの `LocalPrStore` が PR を書くたびに、`revisor:pr:changed` へ PR の id を流す。
- サーバは購読して、自分の印でないものを状態 DB から読み直し、`pull_request.updated` の形で `PrEventStream`
  に渡す (WebSocket の中身は今までと同じ)。`revisor:work:changed` は `review_work.updated` にする。
- サーバ自身の書き込みは今までどおりプロセスの中で配る (KVS には流さない)。

## SPEC-KVS-SIGNALS-ROW-LOCKS: 審査キューの行の lock

R-4 では Postgres の書き込みをすべて全体の advisory lock (`revisor.state-write`) で 1 本ずつにしていた。
R-6 で、審査キュー (jobs) の書き込みを行の lock に変えた (`src/db-row-lock.mjs`)。

- DB の口 (`db-port.mjs`) に `mode: "rows"` を足した。Postgres では READ COMMITTED で始め、全体の lock を取らない。
  SQLite では `"write"` と同じ (BEGIN IMMEDIATE)。
- `JobStore` の書き込みはすべて `"rows"`:

| 操作 | lock |
|---|---|
| 取り出し (`claimNext`) | `FOR UPDATE SKIP LOCKED` (他が持つ行を飛ばす) |
| 投入 (`enqueue`) | 同じ key の transaction の advisory lock (`revisor.job-key`、2 つの int の鍵) + その key の行を id の順に `FOR UPDATE` |
| 昇格・終局・中断 (`promote`・`settle`・`abandonForLocalPr`) | 対象の行を `FOR UPDATE` (中断は id の順) |
| 拾い直し (`reclaimAbandoned`) | running の行を `FOR UPDATE SKIP LOCKED` |
| 保存期間の掃除 (終わった job) | 終わった行を `FOR UPDATE SKIP LOCKED` で 200 行ずつ。持たれている行は次の回に消す |

- PR の記録・リポジトリ・push handoff・採番以外の meta の書き込みは、今までどおり全体の lock (`"write"`)。
- 取り出しは `queued` の行しか見ず、掃除は終わった行しか見ないので、同じ行を取り合わない。互いを待たないことと、
  並べても job が失われず二度取られないことを `test/db/job-row-locks-postgres.test.mjs` で確かめる。

## SPEC-KVS-SIGNALS-TESTS: テスト

- 単体テスト (`npm test`): KVS の口に偽の実装 (`test/helpers/fake-kvs.mjs`) を注入する (モジュールの差し替えは
  使わない)。許可リスト・TTL の無い書き込みの拒否・接頭辞・落ちたときの振る舞い・合図・presence・進捗・
  UI への通知・drain の間隔・ワーカーの配線を確かめる。
- 実機のテスト (`npm run test:db`):
  - `test/db/revisor-kvs-garnet.test.mjs`: `TEST_KVS_URL` のテスト用の KVS (`garnet-test`) で、キーが道具の接頭辞の
    下にだけあり TTL を持つこと、合図と変更通知が別の接続へ届くこと。接頭辞は `@ludiars/test-db` の
    `useKeyPrefix` (`lib/test-db` に写したもの。手で直さない) がくれて、終わったら消す。
  - `test/db/job-row-locks-postgres.test.mjs`: `TEST_DATABASE_URL` の Postgres で行の lock。
  - URL が無いと、skip せずに失敗する。
- Revisor 自身の審査には、まだ DB・KVS のテストを登録しない (`postgres-state-db.md` の SPEC-POSTGRES-STATE-DB-TESTS)。

## 先の段へ渡すもの

- R-8 (二重書き・比較・戻し): KVS は写さない・比べない・戻さない (消えても作り直せるものだけ)。二重書きの間も、
  KVS の合図と通知はどちらの DB を正本にしても同じに動く。行の lock は Postgres を正本にしたときだけ効く
  (SQLite はファイル全体の lock)。
- 切り替え (段階 F): `REVISOR_KVS=on` をサーバの環境に置く。`garnet-app` が動いていて、`REVISOR_KVS_URL` が
  サーバに紐付いていること。
