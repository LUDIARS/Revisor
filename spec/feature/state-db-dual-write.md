---
type: feature
title: "state-db-dual-write — 状態 DB の二重書き・毎晩の比較・読み替えのフラグ・戻しの手順"
description: "状態 DB を SQLite から Postgres へ切り替える途中の段。正本 (読む・採番する側) に書けた書き込みを同じトランザクションの中で影へ写し、削除も両方に当てる。影の失敗では正本を止めず、写せなかった件数を正本に記録する。サーバが毎晩、件数と主キーごとのハッシュで両側を比べ、結果を 30 日残す。env のフラグで読む側を入れ替え、フラグを戻して戻す。"
service: revisor
domain: state-store
tags:
  - database
  - migration
  - postgres
---
# 状態 DB の二重書き

DB の移行計画の R-8 にあたる (設計 §5.4 の段階 D と E)。SQLite の状態 DB を Postgres へ切り替える前に、
両方へ書き、毎晩比べ、読む側をフラグで入れ替えられるようにする。本番の切り替え (段階 F、SQLite への
書き込みをやめる) は R-9 で、この段では扱わない。

関連: `postgres-state-db.md` (Postgres の実装)、`state-db-copy.md` (写しの道具。初回の写しと戻し)、
`state-retention.md` (保存期間の掃除)、`kvs-signals.md` (KVS)。

## SPEC-STATE-DB-DUAL-WRITE: フラグと段階

`src/db-target.mjs` の `resolveDbTarget(env)` が決める。

| `REVISOR_DB_BACKEND` | `REVISOR_DB_DUAL_WRITE` | 開くもの | 段階 |
|---|---|---|---|
| 無し / `sqlite` | 無し / `0` | SQLite だけ (今までどおり) | 〜C |
| 無し / `sqlite` | `1` | 正本 SQLite、影 Postgres | D (二重書き) |
| `postgres` | `1` | 正本 Postgres、影 SQLite | E (読み替え) |
| `postgres` | 無し / `0` | Postgres だけ | F (R-9) |

- フラグを置かなければ今までどおり SQLite だけで動く。
- 二重書きは `REVISOR_DATABASE_URL` が要る (無ければ起動を断る。SQLite だけへは黙って戻らない)。
- `REVISOR_DB_DUAL_WRITE` は `1`/`true`/`on`/`yes` と `0`/`false`/`off`/`no`/空だけを受ける。ほかは設定の誤りとして断る。
- **正本** = 読む側・採番する側・先に書く側。**影** = 正本に書けた書き込みを受ける側。「読み替えのフラグ」は、
  二重書きのまま `REVISOR_DB_BACKEND` を変えること。
- 影の SQLite は、置き場の `revisor.db` (それまで正本だったファイル) そのもの。
- フラグはサーバの環境に置く。ワーカーはサーバから環境を引き継ぐ。

## SPEC-STATE-DB-DUAL-WRITE-PORT: 写し方

二重書きの口 (`src/dual-write/dual-write-port.mjs`) は、DB の口 (`db-port.mjs`) と同じ形で、呼ぶ側
(PR の記録・審査キュー・push handoff の台帳・保存期間の掃除) は 1 つの口として使う。

- 読む (`query`、`mode: "read"` のトランザクション) のは正本だけ。
- 書くトランザクション (`"write"` / `"rows"`) は正本のトランザクションで走らせ、`exec` の文と値を順に覚える。
  呼ぶ側の処理が終わったら、**正本を commit する前に**、覚えた文を影の 1 つのトランザクション (同じ mode) で
  同じ順に流し、影を commit してから正本を commit する。正本の書き込みの lock (SQLite はファイル全体、
  Postgres は全体の advisory lock か行の lock) を持ったまま写すので、プロセスをまたいでも、同じ行への
  書き込みは影にも正本と同じ順で当たる。
- 口の 1 文の `exec` は、1 文の `"rows"` のトランザクションとして同じ道を通る。
- **削除も同じ道を通る**: 保存期間の掃除 (サーバの定期の掃除と `scripts/state-retention.mjs apply`)・
  PR の記録の削除・審査キューの掃除は、二重書きの間は両方に当たる。
- 写さないもの:
  - 読む文。`SELECT … FOR UPDATE`・advisory lock・`nextval` は正本でだけ走る。
  - SQLite の一回きりの移行と形の整え (表・列・trigger の追加、旧 JSON の取り込み、塊の別表への移し)。
    正本が SQLite のときだけ、写さない口 (`unmirrored`) で正本に当てる。影の Postgres は台帳の migration が、
    影の SQLite は正本だった頃の移行が形を持つ。
  - PR 一覧の版 (`meta.pr_list_revision`)。両側の trigger が別々に上げるので値は揃わない。比較からも外す。
- 文は SQLite と Postgres で同じものを使う (`?` の位置パラメータ。Postgres の driver が `$n` に直す。
  方言の分かれる文は口の `kind` で書き分けており、`kind` は正本のもの)。SQL の中で時刻や乱数を作らない
  (値はアプリが作って渡す) ので、同じ文は両側で同じ行を作る。

### 採番 (PR 番号・fast lane の順番)

- **正本が採番する。** 正本で番号を取り (SQLite は meta の counter、Postgres は sequence の `nextval`)、
  影へは「次に渡す番号」(取った番号 + 1) を同じトランザクションで置く。影が SQLite なら meta、
  Postgres なら `setval(<sequence>, <次の番号>, false)`。
- R-7 の写しの直後の sequence は `is_called=false` (次の `nextval` が meta の値を返す)。段階 D では
  影の sequence は `setval(…, false)` でしか動かないので、写した直後と同じ意味のまま揃う。
- 段階 E で正本の Postgres が `nextval` で取った番号は、影の SQLite の meta に「次の番号」として入る。
  E から D へ戻しても、番号は前へ進んだまま続く (同じ番号を二度出さない)。
- `setval` はトランザクションを rollback しても戻らない (Postgres の決まり)。影のトランザクションが
  失敗したときに sequence だけ進んだ場合は、毎晩の比較が採番のずれとして拾う。

## SPEC-STATE-DB-DUAL-WRITE-FAILURE: 片側だけ失敗したとき

正本を優先し、ずれを記録して、比較で拾う。

| 起きたこと | 正本 | 影 | 記録 |
|---|---|---|---|
| 呼ぶ側の処理が失敗した | rollback | 何も流さない | なし |
| 影の書き込みが失敗した (SQL の誤り・接続の切れ・トランザクションの上限) | commit する | rollback | 正本の meta に 1 件 |
| 影が `5 秒` (`DEFAULT_SHADOW_BUDGET_MS`) までに終わらない | commit する | 見捨てる (次の文の前と commit の前に止め、rollback させる) | 1 件 (`shadow_timeout`) |
| 影を開けない (起動時に Postgres が落ちている等) | commit する | — | 1 件。開くのは後の書き込みでやり直す |
| 影の失敗から `30 秒` (`DEFAULT_SHADOW_COOLDOWN_MS`) の間の書き込み | commit する | 写さない (書き込みのたびに待たない) | 1 件ずつ (`shadow_suspended`) |
| 影を commit した後、正本の commit が失敗した | rollback 済み | 影にだけ残る | なし (比較が `unexpected_in_target` / `digest_differs` で拾う) |

- 記録 (`src/dual-write/dual-write-drift.mjs`) は正本の meta の鍵 `dual_write.drift` に、件数・最初と最後の
  時刻・最後の理由の code だけを持つ。正本の書き込みと同じトランザクションで足すので、正本に書けて影に
  届かなかった書き込みは必ず数に入る。SQL・値・主キーは持たない。どの行がずれたかは比較が主キーで拾う。
- 写しの道具 (`copy-schema.mjs` の `metaKeyRole`) はこの鍵を `local_marker` として扱う (写さない)。
- ログ (stderr) に出すのは理由の code (`db_error:<SQLSTATE>`・`transaction_limit:<理由>`・`shadow_timeout`・
  `error:<名前>:<code>`) だけ。誤りの文・値・接続 URL は出さない。
- 影を待つ上限 (5 秒) は、正本のトランザクションの上限 (操作の間 10 秒、全体 30 秒。`db-transaction-handle.mjs`)
  より短くしてある。影が遅くても、正本のトランザクションが上限で落ちることはない。

## SPEC-STATE-DB-DUAL-WRITE-COMPARE: 毎晩の比較

- 二重書きを設定したサーバ (`revisor serve`) だけが走らせる (`src/dual-write/compare-schedule.mjs`)。
  起動の 10 分後に 1 回、その後は毎日 3 時 (この PC の時刻) に。timer はプロセスを生かし続けない。
- 比べるのは写しの道具の突き合わせ (`verifyState`、`src/state-copy/copy-engine.mjs`) で、正本を写す元・
  影を写す先にして、表ごとの件数・主キーごとのハッシュ・採番を比べる。PR 一覧の版は比べない。
  正本と影は読むだけの口で開き、どちらにも書かない。全部の行を 1 つのスナップショットで読むので、
  トランザクションの上限を長くし (60 分、操作の間 60 秒)、SQLite は同じファイルの口の順番待ちに並べない
  別の読み手 (`isolatedReader`) で開く。WAL の読み手は書き込みのロックを待たないので、比べている間も
  サーバの書き込みは止まらない。
- サービスを止めずに比べるので、正本と影を読む間に入った書き込みは ずれ に見える。60 秒あけて最大 3 回比べ、
  - どれか 1 回でもずれが無ければ `clean`
  - 全部の回で、同じ主キー・同じ両側のハッシュのまま残ったずれ (または同じ値のままの採番のずれ) があれば `drift`
  - 全部の回でずれたが、どれも動いていた (書き込みの途中だった) なら `unsettled`
  - 開けない・読めないときは `failed` (理由の code だけ)
- 結果に出すのは表ごとの件数と一致・ずれた主キーと両側のハッシュと code (100 件まで、数は全部)・採番の値・
  写す元の問題の数・記録された「写せなかった書き込み」の数だけ (設計 §4.6)。行の値は出さない。

## SPEC-STATE-DB-DUAL-WRITE-HISTORY: 結果の置き場

- 置き場は状態の錨の隣の `<錨>.dual-write-compare/` で、1 回の結果を 1 つの JSON にする
  (`src/dual-write/compare-history.mjs`)。保存するたびに 30 日より古い結果を消す。
- 保存するときに `clean` の印を付ける: 比較が `clean`、写す元の問題が 0、前回 (同じ正本の結果) から
  「写せなかった書き込み」の数が増えていない。
- 日ごと (UTC) に、その日の結果が全部 `clean` なら clean の日。いまの正本で、最後に結果のある日から遡って
  clean の日が何日続いたかを数える。結果の無い日・clean でない日で止まる。正本を入れ替えた日から数え直す。

## SPEC-STATE-DB-DUAL-WRITE-STATUS: 運用者の道具

```
node scripts/state-dual-write.mjs status --db <revisor.db> [--json]
```

保存した結果のファイルを読むだけで、DB は開かない (接続 URL も要らない)。いまの正本・続けて clean だった
日数・次の段へ進めるか (`readyForNextStage`: 7 日以上)・最新の結果の要約・日ごとの clean を出す。

## 運用者の手順

前提: R-7 の写しの道具で初回の写しを済ませていること (`state-db-copy.md` の「運用者の手順」)。写す元の
SQLite は一回きりの移行が全部済んだ形 (写しの道具がそれを確かめる) で、二重書きはその上に始める。
二重書きの間 (D〜F) はスキーマ (表・列) を足さない。足すなら両方に同時に足す (設計 §5.6)。

### 段階 D に入る (二重書きを始める)

1. Revisor サーバを止め、審査ワーカーが残っていないことを確かめる (`scripts/state-retention.mjs` と
   同じ確かめ。ワーカーの presence の lock が空く)。
2. `revisor.db`・`-wal`・`-shm` を写す (バックアップ)。
3. 写しの道具で pg-local の作業用の DB へ `copy --service-stopped` し、`verify` が通ることを見る。
4. Excubitor のサーバの環境に、その DB の接続 URL を `REVISOR_DATABASE_URL` (Vault から) と、
   `REVISOR_DB_DUAL_WRITE=1` を置く。`REVISOR_DB_BACKEND` は置かない (正本は SQLite のまま)。
5. サーバを起動する。10 分後の比較の結果を `scripts/state-dual-write.mjs status` で見る。
6. 次へ進む目安: 毎晩の比較が 7 日続けて clean (設計 §5.4 D)。

### 段階 E に入る (読み替え)

1. 7 日続けて clean であることを `status` で確かめる。
2. サーバを止め、ワーカーが残っていないことを確かめる (古い設定のプロセスが残ると、lock を取る順番が
   プロセスごとに逆になる。全部を同時に入れ替える)。
3. `REVISOR_DB_BACKEND=postgres` を足す (`REVISOR_DB_DUAL_WRITE=1` は残す)。サーバを起動する。
4. 比較は正本を Postgres にして数え直す。行の lock (`SKIP LOCKED`) が効くのはこの段から。

### 戻しの手順

| いまの段 | 戻し方 | 失うもの |
|---|---|---|
| D をやめる | サーバを止め、`REVISOR_DB_DUAL_WRITE` を外して起動する。作業用の Postgres の DB は消してよい | なし (正本は SQLite のまま) |
| E から D へ | サーバを止め、`REVISOR_DB_BACKEND` を外して起動する (`REVISOR_DB_DUAL_WRITE=1` は残す)。E の間の書き込みは全部 SQLite にも入っている | E の間に「写せなかった書き込み」があれば、その分だけ SQLite が古い (下) |
| E をやめて SQLite だけへ | E から D へ戻した後、D をやめる | 同上 |
| F (R-9) から | 写しの道具の `reverse` で Postgres から新しい SQLite へ写し、置き換える (`state-db-copy.md`) | — |

- 戻す前に `status` で最新の比較と「写せなかった書き込み」の数を見る。E の間にこの数が増えていたら、
  SQLite が受け取っていない書き込みがある。サーバを止めて、写しの道具の `reverse` で Postgres から
  新しい SQLite を作り、それを `revisor.db` の置き場に置き換えてから D で起動する。
- **ずれが出たとき (D の間)**: 正本は SQLite で正しい。影を作り直す: サーバを止め、作業用の Postgres の
  DB を消して作り直し、写しの道具で写し直してから D で起動する。7 日の数え直しになる。
- 戻しも切り替えもサーバの再起動 1 回で、Excubitor から行う。

### R-9 (切り替え) へ渡すもの

- 前提条件 (設計 §5.1、§9): 配備先の PC のディスクの暗号化 (BitLocker) を確かめた、管制の PC が決まっている、
  バックアップと戻す練習が通った、段階 E で比較が続けて clean・レイテンシとエラー率が悪くない。
- 切り替えは `REVISOR_DB_DUAL_WRITE` を外し `REVISOR_DB_BACKEND=postgres` だけにする (段階 F)。
- F の後に戻すために残す SQLite には、何もしなければ保存期間の掃除と削除が届かない (設計 §5.4 の M3)。
  R-9 で、残す期間を最短の保存期間以下にするか、掃除を当て続けるかを決める。

## 守ること

- KVS は写さない・比べない・戻さない (消えても作り直せるものだけ。`kvs-signals.md`)。KVS の合図と通知は
  どちらを正本にしても同じに動く。
- `scripts/state-retention.mjs vacuum` は二重書きの設定のままでは断る (`REVISOR_DB_DUAL_WRITE` を外し、
  サービスを止めて SQLite のファイルにだけ当てる)。
- 二重書きの口も `openRevisorDb` の入口 (`assertDbAccessAllowed`) を通る。CLI・hook のプロセスは開かない。

## テスト

- 単体 (`npm test`。SQLite 同士か、影に偽の口を注入する。vi.mock は使わない):
  - `test/dual-write-port.test.mjs`: 写す順番・読む文と rollback を写さない・採番の写し方・影の失敗・
    上限を超えた影の見捨て・開けない影・cooldown・写さない口。
  - `test/dual-write-state.test.mjs`: 正本も影も SQLite のファイルで、アプリの store・保存期間の掃除・
    読み替え・戻しを通し、`verifyState` で両側が同じになる。比較の clean と drift。
  - `test/revisor-db-contract-dual.test.mjs`: 状態 DB の契約を二重書きの口で回す。
  - `test/dual-write-compare-history.test.mjs`: 結果の置き場・30 日・clean の数え方・時計・道具。
  - `test/db-target.test.mjs`: フラグの読み方。
- Postgres との間 (`npm run test:db`): `test/db/dual-write-postgres.test.mjs` (写した後の段階 D、段階 E と
  行の lock、比較)。
