---
type: feature
title: "state-db-copy — 状態 DB を SQLite と Postgres の間で写す道具"
description: "運用者が手で走らせる写しの道具。SQLite の状態 DB を Postgres の作業用の DB へ写し、件数と主キーごとのハッシュで確かめ、型と NUL の問題を写す前に報告する。試し実行と、Postgres から新しい SQLite へ戻す逆向きも持つ。報告は表名・主キー・ハッシュ・code だけ。"
service: revisor
domain: state-store
tags:
  - database
  - migration
  - postgres
---
# 状態 DB の写しの道具

DB の移行計画の R-7 にあたる。SQLite の状態 DB を Postgres へ写し、写せたことを確かめる道具と、
Postgres から SQLite へ戻す道具。二重書き・毎晩の比較 (R-8) は `state-db-dual-write.md`、切り替え (R-9) は
この段では扱わない。毎晩の比較は、この道具の突き合わせ (`verifyState`) を使う。

道具は `scripts/state-db-copy.mjs` (本体は `src/state-copy/`)。Revisor のサービスもコードもこれを
自動では走らせない。

## SPEC-STATE-DB-COPY-COMMANDS: 使い方

```
node scripts/state-db-copy.mjs scan    --db <revisor.db> [--json]
node scripts/state-db-copy.mjs copy    --db <revisor.db> --target-database <name> --dry-run [--json]
node scripts/state-db-copy.mjs copy    --db <revisor.db> --target-database <name> --service-stopped [--json]
node scripts/state-db-copy.mjs verify  --db <revisor.db> --target-database <name> [--json]
node scripts/state-db-copy.mjs reverse --out <新しい revisor.db> --source-database <name> --dry-run [--json]
node scripts/state-db-copy.mjs reverse --out <新しい revisor.db> --source-database <name> --service-stopped [--json]
```

| 命令 | すること | 書くもの |
|---|---|---|
| `scan` | SQLite を読み取り専用で開き、表ごとの件数・ハッシュ、採番、型と NUL の問題を数える | 無し |
| `copy` | SQLite → 空の Postgres の作業用の DB へ写し、写した先を読み直して突き合わせる | Postgres (`--dry-run` は rollback) |
| `verify` | SQLite と Postgres の件数・主キーごとのハッシュ・採番を突き合わせる | 無し |
| `reverse` | Postgres → 新しい SQLite のファイルへ写し、突き合わせる | 新しいファイル (`--dry-run` は消す) |

- 置き場 (`--db` / `--out`) と接続先の DB の名前 (`--target-database` / `--source-database`) は必須。
  既定の置き場を黙って開かない。`--db` は SQLite のファイルでなければ断る。
- 接続 URL はコマンドラインに置かず、env `REVISOR_COPY_DATABASE_URL` から読む。URL の DB の名前が
  引数の名前と違えば断る (どこへ書くかを運用者が 2 か所で言う)。
- 次の URL は断る: pg-test のテスト用のロール (`ludiars_test`) の URL (本番のデータを pg-test に
  入れない。設計 §5.4 C)、サービスの `REVISOR_DATABASE_URL` と同じ URL (作業用の別の DB へ写す)。
- 書く命令 (`copy` / `reverse`) は `--service-stopped` (サービスを止めた宣言) か `--dry-run` が要る。
  `copy --service-stopped` は審査ワーカーが動いていれば断る (`state-retention.mjs` と同じ確かめ)。
- 誤りの文と報告に URL を出さない。Postgres の誤りは `redactDbError` を通る (SQLSTATE・表名・
  制約名だけ)。
- 終了コード: 問題・ずれが無ければ 0、あれば 1。

## SPEC-STATE-DB-COPY-FLOW: 写し方

1. 写す元を 1 つのスナップショット (読むトランザクション) で読み、行ごとのハッシュと値の検査を取る。
   問題が 1 件でもあれば、写す先に何も書かずに `refused_source_issues` で止める。
2. 写す先の 1 つの書き込みトランザクションで:
   - 写す表がすべて空であることを確かめる (行があれば `target_not_empty` で断る。上書きしない)。
   - 写す元をもう一度読みながら入れる (1 と同じ行かをハッシュで確かめ、違えば `source_changed`)。
   - 採番と PR 一覧の版を合わせる (下の meta の扱い)。
   - 写した先を読み直し、件数・主キーごとのハッシュ・採番を突き合わせる。ずれがあれば
     `verification_failed` で rollback。
   - `--dry-run` は全部が通っても rollback する (`dry_run_rolled_back`)。
3. Postgres の `setval` は rollback で戻らないので、写さなかったとき (試し実行・失敗) は、始める前に
   読んだ sequence の状態へ戻す。試し実行の後に残るのは、Postgres の台帳の migration (スキーマだけ)。
4. `reverse` は、写す先の SQLite をアプリの開き方 (`LocalPrStore`・`JobStore`・`PushHandoffStore`)
   で作ってから写す。表・列・索引・trigger と一回きりの移行の印はアプリが書く。試し実行と、写せな
   かったときは、作ったファイル (`-wal`・`-shm` も) を消す。既に在るファイルには書かない。

トランザクションの上限は、サービスを止めて走らせる道具なので長くする (6 時間・操作の間 10 分。
`COPY_TRANSACTION_LIMITS`)。サービスの口の上限 (30 秒) は変えない。

## SPEC-STATE-DB-COPY-TABLES: 写す表と meta の扱い

写す表と列は `src/state-copy/copy-schema.mjs` の 1 か所に置く: `repositories`・`pull_requests`・
`pull_request_anatomia`・`pull_request_review_reports`・`pull_request_blobs`・`jobs`・
`job_previous_reviews`・`push_handoffs`。

- 列の組が SQLite・Postgres の台帳とずれたら写さない。写す元の SQLite は開いた DB の列を比べ
  (`missing_table` / `missing_column` / `unexpected_column`)、Postgres は台帳の指紋が守る。
  テストが両方の migration と Postgres の `information_schema` をこの表と突き合わせる。
- `pull_request_blobs.body` は Buffer のまま bytea へ写す (縮め直さない。ハッシュも本文のバイト列)。
- 版 1 の text の塊の表 (`pull_request_anatomia` / `pull_request_review_reports`) に行が残っていても
  そのまま写す (アプリが優先して読み、掃除が新しい表へ移す)。

`meta` は行として写さず、鍵ごとに扱いを決める。知らない鍵があれば `unknown_meta_key` で写さない。

| 鍵 | SQLite → Postgres | Postgres → SQLite |
|---|---|---|
| `nextPullRequestNumber` / `nextFastLaneSequence` | `setval(<sequence>, <値>, false)` (次の `nextval` がその値) | sequence の次の値を meta に書く |
| `pr_list_revision` | 写す元と写す先のどちらよりも 1 大きい値 (一覧の cache を古い版と取り違えない) | 同じ |
| `pr_list_revision_schema`・`state_imported`・`jobs_imported`・`jobs_compacted_v1`・`anatomia_split`・`review_report_split` | 写さない。SQLite だけの一回きりの移行の印で、Postgres は読まない。写す元に全部が要る (下) | 写す先を作るときにアプリが書く |
| `retention.last_success_at` | 写さない。掃除を当てた DB の印で、写した先ではサーバが最初の掃除の後に自分で書く | 写さない |

- 採番の値が、使われた番号 (PR の記録の `number`、jobs の `fast_lane_sequence`) の最大以下なら
  `counter_behind`、正の安全な整数でなければ `invalid_counter` で写さない。鍵が無ければ 1 (アプリの
  採番と同じ)。
- 写す元の SQLite には一回きりの移行が済んでいることを求める (`sqlite_migration_pending`):
  上の 6 つの印と、jobs の列が埋まっていること。済んでいない DB は形が違う (記録に解析結果が
  埋まったまま、jobs の列が空のまま)。今の Revisor で一度開くか、`state-retention.mjs apply` を
  当てると済む。

## SPEC-STATE-DB-COPY-CHECKS: 型と NUL の報告

写す前に 1 行・1 列ずつ確かめる (`src/state-copy/row-checks.mjs`)。SQLite の値の事実は DB の側で
取る (`typeof()`、`CAST(... AS BLOB)` のバイト列。node:sqlite は NUL で文字列を切り、安全な整数を
超える整数を読むと問い合わせごと失敗するため)。

| code | 意味 |
|---|---|
| `not_null` | NOT NULL の列 (主キーを含む) が NULL |
| `type_mismatch` | 列の型と違う値 (INTEGER の列の文字列・小数、TEXT の列の BLOB など) |
| `nul_character` | text の列に NUL がある (Postgres の text に入らない) |
| `invalid_utf8` | 保存されたバイト列が正しい UTF-8 でない (読むと置き換わり、写すと値が変わる) |
| `invalid_unicode` | 対になっていないサロゲートを含む |
| `out_of_range` | integer の列の値が 32 bit に、bigint の列の値が安全な整数に収まらない |

方針: 1 件でもあれば写さない。直し方 (その行を消す・直す) は運用者が決める。記録は JSON の文字列なので、
アプリが書いた値の NUL は `\u0000` の 6 文字になっていて、ここには当たらない。

## SPEC-STATE-DB-COPY-DIGEST: 件数とハッシュ

- 行のハッシュ: 列の型から決めた形で値を並べた SHA-256 (`src/state-copy/row-digest.mjs`)。
  driver ごとの違い (BLOB の Uint8Array と bytea の Buffer) を吸収し、NULL と空文字を区別する。
- 表のハッシュ: 主キーのバイト順に「主キー + 行のハッシュ」を並べた SHA-256。並べ方は DB に頼らない。
- 突き合わせのずれは、表・主キー・code (`missing_in_target` / `unexpected_in_target` /
  `digest_differs`)・両側の行のハッシュで返す。

## SPEC-STATE-DB-COPY-REPORT: 報告の形 (設計 §4.6)

報告に出すのは表名・列名・主キー・ハッシュ・件数・採番の値・問題の code・meta の鍵の名前だけ。
行の値・差分の中身・SQL のパラメータ・接続 URL は出さない。問題とずれの一覧は 100 件までで、
件数は全部数える (`total`・`byCode`・`truncated`)。報告を保存するなら、同じく本文を持たない形で
30 日で消す (設計 §4.6。道具は保存しない)。

## SPEC-STATE-DB-COPY-BOUNDARY: DB に触ってよいプロセスとの関係

状態 DB に触れるのはサーバとサーバが起動したワーカーだけ (`db-access-boundary.md`)。この道具は
`scripts/state-retention.mjs` と同じく、サーバを止めた状態で運用者が手で走らせる保守の道具として
境界の外に置く。

- CLI の入口 (`cli.mjs`) を通らず役割を宣言しないので、境界の印 (`assertDbAccessAllowed`) では
  断られない。Revisor の CLI・hook・サーバ・ワーカーのコードはこの道具を呼ばない。
- 本番の接続 URL (`REVISOR_DATABASE_URL`) は読まない。使うのは運用者が env に置く作業用の DB の
  URL (`REVISOR_COPY_DATABASE_URL`) だけで、それがサービスの URL と同じなら断る。AI セッションの
  シェルは Vault の値を受け取らないので、この URL を持つのは運用者だけ。
- 書く命令はサービス停止の宣言か試し実行を要る。

## 運用者の手順 (初回の写し。設計 §5.4 C)

1. Revisor サーバを止め、`revisor.db`・`-wal`・`-shm` を写す (バックアップ)。
2. **推奨**: 写す前に `node scripts/state-retention.mjs apply --db <revisor.db> --service-stopped`
   で保存期間を当て、塊を新しい表へ移しておく (`state-retention.md`)。写す量が減る。道具はこれを
   自動では当てない。
3. `node scripts/state-db-copy.mjs scan --db <revisor.db>` で問題が 0 件かを見る。
4. pg-local に作業用の DB を作る (`LOCALE_PROVIDER builtin`・`C.UTF-8`。pg-test には作らない)。
   その URL を `REVISOR_COPY_DATABASE_URL` に置く (コマンドラインに置かない)。
5. `copy --db <revisor.db> --target-database <name> --dry-run` で試す。
6. `copy --db <revisor.db> --target-database <name> --service-stopped` で写す。
7. `verify --db <revisor.db> --target-database <name>` で確かめる。
8. 試し実行だけで終えるときは、作業用の DB を消す。サーバは SQLite のまま起動する (切り替えは R-9)。

戻すとき (`reverse`) は、Revisor サーバを止めた状態で、新しいファイルへ写してから、そのファイルを
`revisor.db` の置き場へ人が置き換える (道具は既存のファイルを上書きしない)。

## テスト

- SQLite だけで確かめられる部分 (引数と URL の守り、表と migration の突き合わせ、meta の鍵の扱い、
  scan の報告、SQLite → SQLite での写し・試し実行・断り・突き合わせ、ハッシュ):
  `test/state-db-copy.test.mjs` (`npm test`)。
- Postgres との間 (copy・dry run と sequence の戻し・verify・reverse の往復・NUL の断り・空でない
  DB の断り・pg-test のロールの断り・`information_schema` との突き合わせ):
  `test/db/state-db-copy-postgres.test.mjs` (`npm run test:db`)。写す元は合成した SQLite
  (`test/helpers/state-copy-fixture.mjs`)。
