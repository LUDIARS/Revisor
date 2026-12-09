---
type: feature
title: "state-retention — 状態 DB の保存期間と大きな塊の置き場"
description: "PR の記録・大きな塊 (Anatomia の解析結果・審査レポート本文)・審査キュー・push handoff・ワーカーのログに保存期間を決め、サーバが定期に当てる。大きな塊は gzip で縮めて別の表に置き、単一 PR を開いたときだけ読む。既存の大きな DB には運用者が手で当てる。"
service: revisor
domain: state-store
tags:
  - retention
  - privacy
  - database
---
# 状態 DB の保存期間と大きな塊の置き場

DB の移行計画の R-5 にあたる。Revisor の状態 DB にはこれまで保存期間が無く、PR の記録と大きな塊が
増え続けていた。ここで期限を決め、サーバが定期に当てる。値は持ち主の判断 (D8) による。

## SPEC-STATE-RETENTION-INVENTORY: 何が入っているか (棚卸し)

期限を決める前に、各置き場にどんな項目が入るかをコードから洗い出した (書き込む側の実装を読んだ結果。
本番の DB の中身は開いていない)。

| 置き場 | 主な項目 | 人・セッションの識別子 | 会話・発言・本文の引用 | 作業場所のパスなど |
|---|---|---|---|---|
| `pull_requests` (PR の記録) | 状態・段階・判定 (`status`、`checkStatus`、`reasons`、`mergeError`)、リポジトリ・ブランチ・SHA、時刻、`lifecycleEvents` (最大 50、Revisor が作る状態の文)、`title`、AI が差分から作る `narrative` | `author` (提出者の名前)、`sessionId` (提出した AI セッションの ID)、`noticeSessionId` (再審査の通知先)、`fastLaneRequestedBySessionId`、`assignees`、`reviewers`、`bypassMerge.actor` | `body` (PR 本文。AI セッションが書き、会話や Discord の発言を引用しうる)、`sourceLinks` (出典の会話・スレッドへのリンク) | — |
| 解析結果 (Anatomia) | 関数・ファイルの相対パス・複雑度・規約違反・基準の複雑度 | 無し | 無し (コードの構造だけ) | リポジトリ内の相対パス |
| 審査レポート本文 | 試行の id (`attemptId`)・head SHA・段階ごとの記録 (`entries`: AI 審査の文 `reviewerOutput`、計画、テストの結果と出力、セキュリティ検査、Anatomia の要約)。Discord の報告はこの本文から作る | 無し (書き込む前に資格情報らしい行を伏せる) | AI 審査の文が PR 本文・差分・テストの出力を引用しうる | テストの出力に作業ツリーの絶対パスが入りうる |
| `jobs` (審査キュー) | 走る前: 審査の入力 (登録テスト、PR の `title`・`body`・`narrative`、作業ツリーの絶対パス、前回の審査の参照)。終わった後: 要約 (リポジトリ・番号・SHA・レーン・参照) と状態・誤りの文 | 走る前の入力に無し (PR 本文の中を除く) | 走る前の `pullRequest.body` | 走る前の `rootPath`・`reviewRootPath` |
| `job_previous_reviews` | 再検証の job が読む前回の PR 記録の写し (job が終わったら消す) | PR の記録と同じ | PR の記録と同じ | — |
| `push_handoffs` | handoff の文書 (リポジトリ・作業ツリーのパス・理由・ref と SHA)、状態、経過 (承認の応答・時刻) | `session_id` (Concordia のセッション ID)、経過の `sessionId` | 理由 (`reason`) は人や AI が書く文 | 作業ツリーの絶対パス (`cwd`) |
| `repositories` | 登録 (ルートのパス・基準のブランチ・登録テスト・push guard) | 無し | 無し | 登録したリポジトリのパス (設定なので期限を当てない) |
| ワーカーのログ (`<状態の錨>.worker.log`) | 審査ワーカーと、それが起動したツールの標準出力・標準エラー | ツールの出力に入りうる | ツールの出力に入りうる | 入りうる |

Discord・Slack の利用者の ID は Revisor の状態 DB には入らない (報告は webhook へ送るだけで、
送った写しを別に残さない)。

## SPEC-STATE-RETENTION-PERIODS: 期限

値は `src/retention/retention-policy.mjs` の 1 か所だけに置く。

| 対象 | 期限 | 起点 | 消し方 |
|---|---|---|---|
| 大きな塊 (解析結果・審査レポート本文) | 90 日 | PR の起点 | 行を消し、記録に `retention.blobsRemovedAt` を付け、一覧の `reviewReportVersion` を null にする |
| PR の識別子と、引用しうる本文 | 180 日 | PR の起点 | 記録の `author`・`sessionId`・`noticeSessionId`・`fastLaneRequestedBySessionId` を null、`assignees`・`reviewers`・`sourceLinks` を空、`body` を空文字、`bypassMerge.actor` を null にし、`retention.identifiersRemovedAt` を付ける |
| PR の記録 (状態と判定の要約) | 1 年 | PR の起点 | 記録・塊・前回の審査の写しを消す |
| 終わった審査の job (completed / failed) | 30 日 | job の最後の更新 | 行と前回の審査の写しを消す。以前の「200 件まで残す」はやめた |
| push handoff の中身 | 30 日 | 台帳の最後の更新 | 文書を `{ id }`、`session_id` を空、経過を `{"retention":"content_removed"}` にした印にする。id・digest・状態は残す |
| push handoff の印 | 1 年 | 台帳の最後の更新 | 行を消す |
| ワーカーのログ | 14 日 | ログの区切りの始まり | 切り詰めて新しい区切りを始める |

- **PR の起点**は、マージした PR は `mergedAt`、クローズした PR は `closedAt`、それ以外 (開いたまま・
  時刻の無い古い記録) は最後の更新 (`updatedAt`、無ければ `createdAt`)。開いたまま放置された PR にも
  期限が来る。起点の分からない記録には期限を当てない。
- 期限を当てて記録を書き直しても `updatedAt` は動かさない (動かすと起点が先へずれる)。
- 審査が走っている (job が queued / running の) PR には手を付けない。次の回に当てる。
- 識別子は 1 年ではなく 180 日で落とす (Concordia のメタデータの 180 日に揃える)。監査のために残す
  理由は無いと判断した。判定の要約 (状態・段階・理由・SHA・タイトル・状態の文) は 1 年残る。
- push handoff の印を残すのは、同じ id の handoff を二度と実行しない決まり
  (`approved-push-handoff.md` の RV-HP-02) を、中身を消した後も守るため。印にはセッションの ID も
  文書も残らない (digest は handoff とセッションの SHA-256 で、元へは戻せない)。
- ワーカーのログは先頭の 1 行 (`# revisor worker log since <時刻>`) に区切りの始まりを書く。区切りを
  始めてから 14 日を過ぎたら、ワーカーを起動するとき、またはワーカーが居ないときの掃除で切り詰める
  (稼働中のワーカーが書いているファイルは Windows で rename できないため)。先頭の行が無い以前の
  ログは、ファイルの作成時刻を区切りの始まりとみなす。8 MB を超えたときの切り詰めは今までどおり。

## SPEC-STATE-RETENTION-BLOBS: 大きな塊の置き場

- 解析結果と審査レポート本文は `pull_request_blobs` に置く (`src/pull-request-blobs.mjs`)。
  列は `pull_request_id`・`kind` (`anatomia` / `review_report`)・`attempt_id` (その塊を作った
  審査の job の id)・`encoding` (`gzip`)・`sha256` (縮める前の本文のハッシュ)・`raw_bytes`・
  `stored_bytes`・`body` (SQLite は BLOB、Postgres は bytea)・`updated_at`。主キーは
  (`pull_request_id`, `kind`)。
- 本文は JSON を Node 標準の zlib の gzip で縮める。読むときはハッシュを確かめ、合わなければ
  `BlobIntegrityError` で断る (壊れた本文を黙って返さない)。
- 一覧・状態の取得・イベントの追記はこの表を読まない。単一 PR を開いたとき (詳細・審査・再審査の
  入力を作るとき) だけ読む。
- Postgres では版 2 の migration (`src/postgres/migrations/0002_pull_request_blobs.sql`) で足す。
  版 1 は凍結のまま変えない。本文は縮めてあるので `body` の STORAGE は EXTERNAL (TOAST で縮め直さない)。
  SQLite は開くときに同じ表を作る。どちらも PR 一覧の版を上げる trigger を付ける。
- **以前の置き場** (`pull_request_anatomia` / `pull_request_review_reports` の text の表) は消さずに
  残す。そこに行があれば、そちらを優先して読む。新しいコードはそこへ書かず、書くときにその PR の
  古い行を消すので、そこに在る行は移し替えの前の値か、切り替えの途中に古い版のプロセスが書いた
  値で、どちらでもその PR の最新になる。
- 残った古い行は、保存期間の掃除が小分け (1 トランザクション 5 行) に新しい置き場へ移す。期限を
  先に当てるので、期限を過ぎた塊は移さずに消える。

## SPEC-STATE-RETENTION-SWEEP: 誰がいつ当てるか

- 状態 DB の持ち主の Revisor サーバ (`revisor serve`) が、起動の 1 分後に 1 回、その後 6 時間ごとに
  当てる (`src/retention/retention-schedule.mjs`)。timer はプロセスを生かし続けない。
- 1 回の流れ: 表を揃える (SQLite の一回きりの移行) → PR の期限 (1 件 1 トランザクション。中で記録を
  読み直して判断する) → 記録の無い塊を消す → job と push handoff の期限 (終わった job は 200 行ずつ。
  Postgres では全体の lock を取らずに `FOR UPDATE SKIP LOCKED` で取り、取り出しと互いを待たない。
  `kvs-signals.md` の SPEC-KVS-SIGNALS-ROW-LOCKS) → 以前の置き場の塊を
  最大 20 バッチ移す → `meta` の `retention.last_success_at` を書く → ワーカーが居なければ
  ワーカーのログを回す。
- サーバのログに出すのは数だけ (`Revisor retention: pullRequestsDeleted=… blobsRemoved=…`)。
  PR の id・本文・識別子は出さない。失敗したら誤りの文 (DB の誤りは `redactDbError` を通したもの)
  を出し、次の回にやり直す。
- サーバは VACUUM をしない。消した分は SQLite のファイルの空きになるだけで、ファイルは縮まない。
- 審査ワーカー・CLI・hook は掃除をしない。

## SPEC-STATE-RETENTION-EXISTING-DB: 既存の大きな DB に当てる (運用者)

既存の DB (塊が版 1 の表に text で入っている) に期限を当て、ファイルを縮める手順。Revisor の
サービスもコードもこれを自動では走らせない。道具は `scripts/state-retention.mjs`
(本体は `src/retention/state-retention-tool.mjs`)。DB のパスは必ず `--db` で渡す (既定の置き場を
黙って開かない)。出すのは数と大きさだけ。

```
node scripts/state-retention.mjs report --db <revisor.db> [--now <ISO>] [--json]
node scripts/state-retention.mjs apply  --db <revisor.db> --service-stopped [--now <ISO>] [--json]
node scripts/state-retention.mjs vacuum --db <revisor.db> --service-stopped --backup <copy> [--json]
```

- `report`: 読み取り専用で開き、何が消える・移るか (`wouldRemove`)、表ごとの行数と大きさ、
  ファイル・WAL・空きの大きさを数える。古い版の DB に新しい表が無くても、接続の中だけの一時表で
  数える (ファイルには書かない)。
- `apply`: サービスを止めてから。表を揃え (SQLite の一回きりの移行を含む)、期限を当て、以前の
  置き場の塊を全部縮めて移し、ワーカーのログを回す。ワーカーが動いていれば断る。
- `vacuum`: サービスを止め、止めた DB の写しを取ってから。写しが SQLite のファイルとして在ることを
  確かめ、`wal_checkpoint(TRUNCATE)` → `VACUUM` → `wal_checkpoint(TRUNCATE)` の順に行う。
  VACUUM は DB と同じくらいの空きディスクを使う。SQLite だけ (Postgres は自身の夜の手順で縮める)。

手順 (運用者):

1. Revisor サーバを止める (審査ワーカーも終わるのを待つ)。
2. `revisor.db`・`revisor.db-wal`・`revisor.db-shm` を別の場所へ写す (バックアップ)。
3. `report` で対象の数と大きさを見る。
4. 新しい版の Revisor で `apply --service-stopped` を走らせる。
5. `vacuum --service-stopped --backup <2 の写し>` でファイルを縮める。
6. Revisor サーバを起動する。以後はサーバが 6 時間ごとに期限を当てる。
7. 動きを確かめたら、2 の写しを期限 (塊は 90 日) より長く持たない。

4 と 5 を飛ばしても、新しい版のサーバが期限を当て、塊を小分けに移す。ファイルを縮めるのは 5 だけ。
Postgres へ写す (R-7、`state-db-copy.md`) 前に当てると、写す量も減る。写しの道具はこれを自動では当てない。

## Concordia の `/v1/privacy` との関係

Revisor には人ごとの削除が無い。Revisor に入った識別子と本文は、上の期限まで残る。
Concordia の `not_covered` に Revisor の期限を書く (文は R-5 の報告で渡す。Concordia 側の変更)。

## テスト

- 置き場と期限の振る舞いは `test/shared/revisor-retention-contract.mjs` の 1 つの契約で書き、
  SQLite (`test/revisor-retention-contract-sqlite.test.mjs`、`npm test`) と Postgres
  (`test/db/revisor-retention-contract-postgres.test.mjs`、`npm run test:db`) の両方で走らせる。
- 部品・道具・サーバの時計は `test/state-retention.test.mjs`、ワーカーのログは
  `test/worker-spawn.test.mjs`、版 2 の migration は `test/postgres-migrations.test.mjs` と
  `test/db/postgres-schema.test.mjs`。
