---
type: feature
title: "plan-execution — Augur の実行計画を順序づけて並列に走らせる"
description: "Augur が作った実行計画 (ExecutionPlan) のノードを、Revisor が自分の子プロセスとして、計画の順位・容量・資源リースに従って並列に起動し、ノードごとの結果 (NodeOutcome) を書き出す。通過の予測は進行に合わせて更新するが、検証結果には関与しない。"
service: revisor
domain: runtime-execution
tags:
  - execution-plan
  - parallel-tests
  - resource-lease
  - prediction
status: draft
related:
  - ./review-concurrency.md
  - ./non-code-registered-tests.md
  - ./cloud-build-exchange.md
updated: 2026-12-23
---

# plan-execution — Augur の実行計画を順序づけて並列に走らせる

## 1. 位置づけ

**まだ審査の流れには組み込んでいない。** 入口は `revisor-native plan-run` だけで、
登録テストの経路 (`registered_checks`) と審査の判定は現行のままである。Node 版に対応する
実装はなく、C++ 版 (`native/`) だけにある。

- 何を起動するかは Augur が決める (計画の `launch`)。Revisor は起動と停止、順序と同時実行、
  資源の調停、結果の書き出しだけを受け持つ。
- 結果の解釈 (テスト単位の合否、RunRecord の確定) は Augur の `ingest` / `seal` が行う。
- 実装は `native/src/worker/plan_scheduler.{hpp,cpp}` (判断。I/O もスレッドも時計も持たない) と
  `native/src/worker/plan_executor.{hpp,cpp}` (プロセスの起動と結果の書き出し)。

## 2. 入口

```
revisor-native plan-run --plan <file> --worktree <dir> --outcomes <dir>
                        [--generation <n>] [--max-parallel <n>] [--cpu <n>] [--ram-mb <n>]
```

- 計画を最後まで走らせ、`<outcomes>` にノードごとの結果を書き、実行のまとめを JSON で標準出力に出す。
- 終了コード: 0 = 実行した (ノードの成否は問わない)、1 = 使い方の誤り・受け付けない計画、2 = 内部エラー。
- 既定値: `--max-parallel` と `--cpu` は論理コア数、`--ram-mb` は無制限、`--generation` は 0。
- 受け付けない計画は `{"error":{"code","message"}}` を標準出力に出す。

## 3. 計画の検査

計画の `schema` は `augur.execution-plan/1` だけを受け付ける。次の計画は実行せずに拒否する。
推測で補って走らせることはしない。

| 符号 | 条件 |
| --- | --- |
| `schema_unsupported` | `schema` が違う |
| `plan_invalid` | `nodes` がない、`nodeId` / 整数の `order` がない、`order` が重複、ノード名が結果ファイル名に使えない、資源の指定が矛盾する (下記) |
| `plan_duplicate_id` | 同じ `nodeId` が 2 つある |
| `plan_unknown_requirement` | `requires` / `cleanupOf` が計画にないノードを指す |
| `plan_invalid_role` | `role` が `setup` / `test` / `cleanup` 以外、`cleanupOf` が setup を指さない、1 つの setup に cleanup が 2 つ |
| `plan_cycle` | `requires` が循環する、または自分の setup の cleanup を前提にしている |

資源の指定の矛盾とは次の 2 つ。どちらも走らせると止まるので、計画の誤りとして扱う。

- setup が shared で持つ資源を、その配下のノードが exclusive で求める。
- 互いに前後関係のない 2 つの setup が同じ資源を持ち (どちらかが exclusive)、両方を前提にするノードがその資源を求める。

省略できる欄は既定で読む: `requires` / `resources` は空、`cost.cpu` は 1、`cost.ramMb` は 0。
知らない欄は無視する。知らない値は厳しい側に倒す: `isolation` は `declared` 以外をすべて
`unknown`、資源の `mode` は `shared` 以外をすべて exclusive、`predictability` は既知の 5 値以外を
`unknown` として扱う。

## 4. 開始の順序と容量

- 前提 (`requires`) がすべて成功したノードが開始候補になる。成功とは `exited` かつ終了コード 0。
- 候補の中では計画の `order` の小さい順に始める (`order` は Augur が決める)。
- 同時に走るノード数は `maxParallel` まで。`cost.cpu` と `cost.ramMb` の合計は容量を超えない。
  容量を単独で超えるノードは、ほかに何も走っていないときに限り始める (永久に待たせない)。
- 容量や資源を待っている `isolation: declared` のノードは、後ろの候補に追い越されてよい。
- `isolation: unknown` のノードは単独で走る。ほかのノードが 1 つでも走っていれば始めず、走っている
  間は何も始めない。
  - それより `order` の小さいノードがまだ終わっていない間は、どのみち始められないので、後ろの候補が
    先に始めてよい (空いている枠を使う)。
  - それが「終わっていないノードのうち `order` が最小」になり、資源が取れる状態になったら、新しい
    ノードは始めない。走っているノードが終わりしだい始まるので、追い越されて飢えることがない。
  - 資源を待っている間は後ろを止めない。

## 5. 資源リース

- ノードの `resources` は全部まとめて取るか、何も取らないかのどちらか。一部を持ったまま待たない。
- `shared` 同士は共存し、`exclusive` は単独で持つ。
- 資源ごとに到着順を守る。先に待っている要求と両立しない後着の要求は、追い越さない
  (exclusive の待ちがあれば、後から来た shared は入れない)。待っている要求は、いま取れない資源に
  ついてだけ後着を止める。
- setup の資源は、その setup の開始から **組が閉じるまで** 持ち続ける。組が閉じるのは、cleanup
  (`cleanupOf` がその setup を指すノード) が終端になったとき、cleanup がなければ配下のノード
  (その setup を直接・間接に前提とするノード) がすべて終端になったとき。
- 組の中のノードが同じ資源を求める場合、組の中だけで調停する (配下の 2 ノードがともに exclusive
  なら重ならない)。組が外に対して持っているリース自体は待たない。
- リースの持ち主は `<executionPlanId>/<nodeId>`、資源の鍵は `id`。いまの実装は 1 回の実行の中だけで
  調停する (`InProcessLeaseTable`)。別の PR・別プロセスとの調停は `LeaseTable` の別実装として後で
  足す。`scope` は読むが、まだ鍵に使っていない。
- 何も走っておらず、開始候補がすべて「この実行の中の誰も返さないリース」を待っている場合は、
  待ち続けない。先頭の候補を `not_started` にし、`blockedBy` にリースの持ち主を入れる。
  計画の資源の組み方の誤りであり、通過扱いにはしない。

## 6. 依存の失敗・cleanup・取消

- 前提が成功以外で終わったノードは起動せず `not_started` にし、`blockedBy` に原因のノードを入れる。
  原因は連鎖の根 (自分で失敗したノード) で、途中の `not_started` ではない。
- 時間切れ・起動失敗・出力超過・知らない `termination` は、すべて失敗として扱う。成功とみなすのは
  `exited` かつ終了コード 0 だけ。
- cleanup は、対応する setup が起動され、その配下がすべて終端になったら始める。配下や setup 自身が
  失敗していても、取消の後でも走る。cleanup の `requires` は順序としてだけ読む (成功を求めない)。
- setup が一度も起動されなかった場合 (前提の失敗、取消、起動前の拒否) は、cleanup を `not_started`
  (`blockedBy` は setup) にする。
- 取消: 未開始のノードは `cancelled` にする。走っているノードは `launch.stop` に従って止める。
  起動済みの setup の cleanup は取消の後も走らせ、cleanup 自体は取消で止めない。

## 7. 起動と停止

- `launch.argv` を shell を介さずに起動する。子プロセスはノードごとに独立したプロセスグループ
  (Windows は Job Object) に入る (`lapilli::process::run`)。時間切れ・取消・出力超過では、孫を含む
  プロセスツリー全体を終わらせる。
- `launch.cwd` は worktree からの相対パス。シンボリックリンクを解決した結果が worktree の外に出る、
  またはディレクトリでない場合は起動せず `launch_failed` にする。
- 子に渡す環境変数は `launch.envAllow` に名前があり、実行側の環境に存在するものだけ。
  `AUGUR_` で始まる名前は、`envAllow` にあっても渡さない。
- `launch.timeoutMs` を超えたら `timed_out` (欄がなければ 600000)。標準出力・標準エラーのどちらかが
  上限 (既定 64 MiB) を超えたら `output_overflow`。
- `argv` と `stop.argv` の中の `{nodeRunId}` は、そのノードの実行 ID に置き換える。
- 取消のときの止め方は `launch.stop.mode` による。`kill-tree` はツリーを終わらせる。`none` は止めず、
  ノード自身の時間制限まで走らせる。`command` は `stop.argv` を実行し、`stop.graceMs` (既定 10000)
  までノードの終了を待ち、終わらなければツリーを終わらせる。知らない mode は `kill-tree` と同じ。
- 終わり方 (`termination`) は `exited` / `timed_out` / `cancelled` / `not_started` / `launch_failed` /
  `output_overflow`。`exitCode` は `exited` のときだけ整数で、それ以外は null。この実行が送って
  いないシグナルで終わった子は `exited`、終了コード 128 + シグナル番号とする。

## 8. ツリー hash と結果の書き出し

- 起動したノードの前後で、作業ツリーの git tree hash を取る。未コミットの変更と、無視されていない
  未追跡ファイルを含む。実際の index には触れず、index の写しに `git add -A` して `git write-tree`
  する。計算は 1 つずつ直列に行う。
- 起動前の hash が取れなければ起動せず `launch_failed` にする。起動後の hash が取れなければ
  `treeHashAtEnd` を空文字にする (開始時と一致しないので、合格にはならない)。
- ノードごとに `<outcomes>/<nodeId>.json` (NodeOutcome、`schema: revisor.node-outcome/1`) を書く。
  起動しなかったノード (`not_started`、未開始の `cancelled`、`launch_failed`) にも書き、その場合は
  ツリー hash と出力の欄を持たず、`startedAt` と `finishedAt` を同じ時刻にする。
  `blockedBy` は `not_started` のときだけ持つ。
- 起動したノードの標準出力・標準エラーは、切り詰めずに `<nodeId>.stdout` / `<nodeId>.stderr` に
  保存し、NodeOutcome にファイル名・SHA-256・バイト数を書く。
- `environment` は実際に走った `os` / `arch` と、計画のノードが `environment.profile` を持つ場合は
  その値。ツールチェーンの版はまだ記録していない。

## 9. 通過の予測

計画の各ノードは `predictability` (`failing` / `unknown` / `volatile` / `exposed` / `stable`。Augur が
履歴から決める) を持つ。Revisor は実行の進行に合わせて、世代の予測を次の順に決める。

| 順 | 条件 | 予測 | 理由 |
| --- | --- | --- | --- |
| 1 | setup / test のノードが成功以外で終端になった (`cancelled` を除く) | `hold` | `node_failed:<nodeId>` |
| 2 | 未終了の test ノードに `failing` がある | `hold` | `remaining_failing:<nodeId>` |
| 3 | `cancelled` で終わったノードがある | `uncertain` | `cancelled` |
| 4 | 未終了の test ノードに `unknown` / `volatile` / `exposed` がある | `uncertain` | `remaining_uncertain:<件数>` |
| 5 | 未終了のノードが残る (test は `stable` だけ) | `continue` | `remaining_stable:<件数>` |
| 6 | setup / test がすべて成功で終わった | `continue` | `all_passed` |

- 予測は助言であり、ノードの終わり方や検証結果を変えない。cleanup の成否は予測に入れない。
- 3 行目は共有契約の草案にはなく、この実装で足した。取り消した世代を `continue` と言わないため。
- 実行のまとめの `predictionTimeline` に、予測または理由の種類が変わった時点を記録する。
  最初の項目は、何も走らせる前の予測である。

## 10. 実行のまとめ

`plan-run` が出力する JSON。

- `executionPlanId`、`planDigest`、`generation`、`capacity` (`maxParallel`、`cpu`、`ramMb`。無制限は null)、
  `startedAt`、`finishedAt`、`wallMs`、`peakParallel`、`cancelled`。
- `nodes[]`: `nodeId`、`order`、`role`、`predictability`、`termination`、`exitCode`、`blockedBy` (あれば)、
  `startedAtMs`、`finishedAtMs`、`waitedMs`、`detail` (起動できなかった理由など、あれば)。
  時刻は実行開始からのミリ秒。`waitedMs` は前提がそろってから起動までの時間で、開始前のツリー hash
  の計算時間を含む。
- `predictionTimeline[]`: `atMs`、`prediction`、`reason`。

## 11. 未対応・未確認

- 審査の流れ (登録テスト、世代管理、取消、判定) への組み込み。影運転もまだない。
- 別の PR・別プロセスとの資源調停、停止を確認できない資源の隔離 (quarantined)。
- 全体の期限 (世代の期限)。いまはノードごとの `launch.timeoutMs` と外からの取消だけがある。
- Windows での動作。プロセスの起動と停止は Lapilli の実装に任せているが、この機能のテストは
  POSIX の `sh` を使っており、Windows では実行していない。
- 実行環境の照合に使うツールチェーンの版の記録。
