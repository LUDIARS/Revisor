---
type: interface
title: "サービス間の接続"
description: "ほかのサービスが Revisor の API を直に呼ぶための接続。設定、相手の確かめ方、操作と error の番号。"
service: revisor
domain: service-link
status: implemented
related:
  - ./README.md
  - ./local-pr.md
  - ./repository.md
  - ./cli.md
updated: 2026-12-31
---

# サービス間の接続

ほかのサービスは、HTTP の口のほかに、AIFormat の [サービス間 transport](https://github.com/LUDIARS/AIFormat/blob/main/protocol/service-transport.md) で
Revisor を呼べる。運ぶ部品は [Celeritas](https://github.com/LUDIARS/Celeritas) で、同じ PC では管 (Windows は名前付きパイプ、Linux は Unix ドメインソケット) を使う。C++ 版だけにあり、実装は `native/src/wire/`。

**設定しなければ開かない。** 開いても、今の HTTP の口の動きは変わらない。

## 設定

`revisor config service-link set --stdin` に、次の JSON を一つ渡す。値は、ほかの資格と同じ暗号化した設定に入る。`status` は、設定があるかどうかだけを出す。
`remove` で消す。`revisor serve` は起動のときに読むので、変えたら起動し直す。設定があるのに読めないか、形が違えば、起動しない。

| 項目 | 必須 | 内容 |
|---|---|---|
| `privateKey` | 必須 | Revisor の Ed25519 の秘密鍵 (PEM)。機密 |
| `cernereKeys` | 必須 | Cernere の公開鍵の指紋 (SHA-256、小文字の hex 64 桁) の配列。Cernere が起動の記録に出す。鍵を替える間だけ、2 つ書ける |
| `cernereUrl` | 任意 | Cernere が別の PC にあるときの `wss://` の URL。同じ PC にあれば使わない |
| `clientId`、`clientSecret` | 必須 | Cernere に登録した Revisor の資格。後のほうは機密 |
| `workers` | 任意 | 受けてよい Concordia のワーカー (`concordia_worker_…`) の名前。16 個まで。書かなければ、どのワーカーも受けない |

- 証明書は、起動のたびに秘密鍵から作る。相手は公開鍵の指紋だけを見る。Revisor の指紋は、起動のときに `Revisor service link: open …` の行に出る。
- 受けるのは同じ PC からの接続だけ。要求ごとに Celeritas が確かめた経路も見る。リモート経路からの要求は、資格が有効でも `REVISOR_UNAUTHENTICATED` で断る。Cernere へ発信した要求の応答は対象外。
- 運び方の版は 4 (`ludiars-service/4`)。違う版の相手とはつながらないので、両方のサービスを同じ版にそろえる。
- 相手とは、同じ利用者の実行時の置き場で落ち合う。Linux では、環境変数 `XDG_RUNTIME_DIR` が、どのサービスでも同じ (または、どこにも無い) ようにする。

## 相手の確かめ方

Cernere の [サービス間の接続の API](https://github.com/LUDIARS/Cernere/blob/main/spec/interface/service-link.md) に従う。相手の一覧は Cernere から受け取り、
変わるたびに、張ってある接続も見直す。

1. 接続の相手が示した鍵が、一覧にある。
2. 要求ごとに、資格の署名、期限、宛先、呼ぶ側、接続の鍵、登録の世代が合う。合わなければ `REVISOR_UNAUTHENTICATED`。
3. 呼んだサービスが、その操作の「使う相手」に入っている。入っていなければ `REVISOR_FORBIDDEN`。

ワーカーは、これに加えて、設定の `workers` に名前がある物だけを受ける。無ければ接続できず、要求ごとにも見て `REVISOR_UNAUTHENTICATED` で断る。

### 同じ Cernere に登録した、別の組織

1 つの Cernere に 2 つの組織を登録すると、どちらの鍵も資格も、同じ認証局が確かめた正しい物になる。資格に組織の欄は無いので、組織は次の 3 つで分ける。

| 段 | 決める所 | 別の組織のサービス |
|---|---|---|
| つなぐ組 | Cernere の登録 (`service_link.allow`) | 組が無ければ一覧に入らず、接続できない |
| ワーカーの名前 | この PC の設定の `workers` | 組を誤って許しても、名前が無ければ接続できない |
| 操作の「使う相手」 | Revisor の表 | `concordia` ではない管制は、組を誤って許しても、どの操作も `REVISOR_FORBIDDEN` |

- `concordia`、`memoria`、`augur` の名前は、1 つの Cernere に 1 つずつしか登録できない。別の組織の管制は別の名前になる。
- 分けるのは、サービス間の接続である。同じ PC の中の鍵の要らない読み取り ([local-pr.md](./local-pr.md#同じ-pc-だけの口-http)) は、その PC で動くどのプログラムにも答える。
  2 つの組織のワーカーを、1 つの Revisor のある PC に同居させない。
- 試験は `native/tests/wire/test_org_separation.cpp`。Cernere は偽物で、鍵・署名・接続・DB は本物。

利用者の証明 (`subjectAuth`) の付いた要求は、どの操作でも `REVISOR_UNAUTHENTICATED` で断る。Cernere につながらなくても Revisor は起動し、つながるまで試し続ける。
一覧を一度も受け取っていない間は、Cernere のほかとはつながらない。

## 番号

契約の番号 `0x08` と、下の番号は、AIFormat の台帳へ登録するまでの仮の割り当てである。`contractVersion` は 1。

| `operation` | 名前 | 使う相手 |
|---|---|---|
| `0x0801` | [`local-pr.list`](./local-pr.md#local-prlist) | `concordia`、`memoria`、`augur`、`concordia_worker_…` |
| `0x0802` | [`local-pr.read`](./local-pr.md#local-prread) | `concordia`、`concordia_worker_…` |
| `0x0803` | [`local-pr.submit`](./local-pr.md#local-prsubmit) (チェーン) | `concordia` |
| `0x0804` | [`local-pr.review`](./local-pr.md#local-prreview) (チェーン) | `concordia` |
| `0x0805` | [`local-pr.merge`](./local-pr.md#local-prmerge) (チェーン) | `concordia` |
| `0x0806` | [`service.version.read`](./repository.md#serviceversionread) (チェーン) | `concordia` |
| `0x0807` | [`repository.changes.read`](./repository.md#repositorychangesread) (チェーン) | `concordia` |
| `0x0808` | [`repository.list`](./repository.md#repositorylist) | `concordia` |
| `0x0809` | [`local-pr.report.read`](./local-pr.md#local-prreportread) | `concordia` |
| `0x080a` | [`local-pr.promote`](./local-pr.md#local-prpromote) | `concordia` |
| `0x080b` | [`local-pr.close`](./local-pr.md#local-prclose) | `concordia` |
| `0x080c` | [`local-pr.verification.record`](./local-pr.md#local-prverificationrecord) | `augur` |
| `0x080d` | [`state.wait`](./local-pr.md#statewait) | `concordia`、`concordia_worker_…` |

`concordia_worker_…` は、管制 (Concordia) が別の PC に移ったとき、本社の PC に残る側の名前である。`concordia_worker_` の後に英小文字、数字、`_` が続く
50 文字までの名前 (Cernere に登録できる形) で、Cernere に登録してあり、設定の `workers` にもある物だけが通る。読むことと、変わるまで待つことしかできない。提出、審査、マージ、取り下げ、報告の本文は断る。

ほかの操作は、画面と CLI だけが使い、呼ぶサービスが無いので、ここに載せない。`quiz.…` も、C++ 版の Concordia は呼んでいない。

| `code` | 名前 | `retryable` |
|---|---|---|
| `0x0801` | `REVISOR_VERSION_UNSUPPORTED` | 0 |
| `0x0802` | `REVISOR_UNAUTHENTICATED` | 0 |
| `0x0803` | `REVISOR_FORBIDDEN` | 0 |
| `0x0804` | `REVISOR_INVALID_ARGUMENT` | 0 |
| `0x0805` | `REVISOR_BUSY` | 1 |
| `0x0806` | `REVISOR_INTERNAL` | 1。待っても変わらない失敗 (応答が 1 MiB を超えたなど) では 0 |
| `0x0807` | `REVISOR_LOCAL_PR_NOT_FOUND` | 0 |
| `0x0808` | `REVISOR_REPOSITORY_NOT_FOUND` | 0 |
| `0x0809` | `REVISOR_PR_NOT_OPEN` | 0 |
| `0x080a` | `REVISOR_PR_ALREADY_MERGED` | 0 |
| `0x080b` | `REVISOR_STALE_REVIEW` | 0 |
| `0x080c` | `REVISOR_MERGE_IN_PROGRESS` | 0 |
| `0x080d` | `REVISOR_REVIEW_IN_PROGRESS` | 0 |
| `0x080e` | `REVISOR_FAST_LANE_UNAVAILABLE` | 0 |
| `0x080f` | `REVISOR_BASE_MISMATCH` | 0 |
| `0x0810` | `REVISOR_NOT_QUEUED` | 0 |
| `0x0811` | `REVISOR_REPORT_NOT_READY` | 1 |

## チェーン

チェーンの操作は、`ReadChain` と `CancelChain` も受ける。封筒と番号は AIFormat の
[ステートフルプロセスチェーン](https://github.com/LUDIARS/AIFormat/blob/main/protocol/stateful-process-chain.md) のとおり。受け付けたチェーンは、状態 DB の
表 `service_chains` に置き、`retainMs` の間残す (読むだけの `service.version.read` と `repository.changes.read` は、メモリにだけ置く)。一つの DB のチェーンは、一度に一つのプロセスだけが持つ。
同じ `chain` で送り直すと、PR がその後どう変わっていても、前に受け付けたチェーンの今の姿を返す。

止めるときは、新しい仕事を始めずに、受けた要求に最長 1 秒の間答えてから接続を閉じる。順番を待っていたマージは、その間に `interrupted` で終わる。

再起動の時に途中だったチェーンは、操作によって次のようになる。

| 操作 | 再起動の後 |
|---|---|
| `local-pr.merge` | `interrupted` で終わったものとして読める |
| `local-pr.submit`、`local-pr.review` | 審査は別のプロセスで続いている。`ReadChain` でも、同じ `chain` で同じ要求を出し直しても、続きを読める。受け付けただけでまだ提出していなかった要求は、起動の後に提出する。中身の違う要求は `CHAIN_CONFLICT` |
| `service.version.read`、`repository.changes.read` | 残らない。もう一度頼む |

## 値の形

要求と応答の項目は、HTTP の口と同じ名前と意味にする。transport は小数を運ばないので、PR の記録の中の数は、整数なら整数のまま、
小数なら 10 進の文字列 (`12.5` なら `"12.5"`) で運ぶ。UTF-8 として壊れた文字は U+FFFD に置き換える。

## Linux での wire v4 の確認

リポジトリ直下で、[C++ 版](../../native/README.md) のビルド後に実行する。Linux のテストには Python 3.9 以降と Git も使う。

```sh
ctest --test-dir native/build --no-tests=error --output-on-failure \
  --test-output-size-passed 65536 --output-junit sfpc.xml \
  -j 3 -R '^revisor[.]native[.](service_link(_config)?|merge_chains|link_host|review_orders|state_feed|org_separation|review_chains?|concordia_notices|sfpc_v4|test_units|plan_executor|plan_scheduler)$' &&
python3 native/tests/wire/require_sfpc.py native/build/sfpc.xml
```

- `revisor.native.sfpc_v4` は一時ディレクトリに試験鍵、DB、競合する Git の枝を作る。
  `revisor config service-link set --stdin` で設定し、`revisor-native serve` と
  `revisor_native_link_peer` を別プロセスで動かす。Cernere と呼び手は試験用で、通信は Linux の Unix ドメインソケットを使う。
  v3 の確認は、同じソケットへ v3 だけを提示した TLS ClientHello に対して、ServerHello の前に接続が閉じるか、ALPN を断る警告が返ることを見る。
  提出は競合で、再審査は必須検査を満たせず `action_required` となる。チェーンが `succeeded` でも、その PR をマージできるという意味にはならない。
- `review_orders` では、試験用のワーカーの記録を使い、再起動後の ReadChain と提出の回数を確かめる。
  応答の番号違いについては、実際の ReadChain 応答を元に Portus の受信処理へ異なる chain、call、requestId を与える。
  `review_chain` の検査進捗と `service_link` のリスク値は試験用の記録を使う。
- Linux CI は CTest の失敗に加えて、必要な結果が無い、飛ばされた、または応答や拒否の記録が欠ける場合も失敗する。

### 検査の時間と委託先の状態

`local-pr.submit` と `local-pr.review` で、`setup` の `result.bundles[]` に単独のテストの `timing` を任意で付ける。
承認済みの管理側が検査計画に `testTiming` を添えた場合に限る。PR の要求には追加しない。

- `testTiming` は候補の `prHeadSha`、計画の `planDigest`、環境と方針を含む `poolDigest`、チケット全体の `run`、実行順の `tests[]` を持つ。
  テスト名と順、head が合い、3 つの digest が揃った場合だけ、該当行の予測を提示する。
- `predictedMs` は依存取得、ビルド、待ちを除いたテスト時間。300000 を超えるときにだけ `speculativeParallelRequested` が真。実行先や並列数は既存の計画、許可、依存関係、資源枠で決まる。
  `queueMs`、`remainingMs`（setup 終了時から終了見込みまで）、履歴の `p50Ms`、`p95Ms` は分かる分だけ渡す。
- `state` は `waiting`、`running`、`awaiting_seal`、`failed`、`cancelled`、`timed_out`、`superseded`、`quarantined`。これは作業状況で、合格を示さない。
  実行後は単独の `bundle` の結果に `durationMs` と、予測があれば `predictionErrorMs`（実測から予測を引いた値）を付ける。
  複数テストをまとめた束の合計を単体の予測には使わない。
- この通知で実行指示、承認、結果の再利用を行わない。正規の検査と審査は従来どおり必要。
