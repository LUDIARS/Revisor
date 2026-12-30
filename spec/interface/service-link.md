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
updated: 2026-12-30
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

- 証明書は、起動のたびに秘密鍵から作る。相手は公開鍵の指紋だけを見る。Revisor の指紋は、起動のときに `Revisor service link: open …` の行に出る。
- 受けるのは同じ PC からの接続だけ。
- 運び方の版は 4 (`ludiars-service/4`)。違う版の相手とはつながらないので、両方のサービスを同じ版にそろえる。
- 相手とは、同じ利用者の実行時の置き場で落ち合う。Linux では、環境変数 `XDG_RUNTIME_DIR` が、どのサービスでも同じ (または、どこにも無い) ようにする。

## 相手の確かめ方

Cernere の [サービス間の接続の API](https://github.com/LUDIARS/Cernere/blob/main/spec/interface/service-link.md) に従う。相手の一覧は Cernere から受け取り、
変わるたびに、張ってある接続も見直す。

1. 接続の相手が示した鍵が、一覧にある。
2. 要求ごとに、資格の署名、期限、宛先、呼ぶ側、接続の鍵、登録の世代が合う。合わなければ `REVISOR_UNAUTHENTICATED`。
3. 呼んだサービスが、その操作の「使う相手」に入っている。入っていなければ `REVISOR_FORBIDDEN`。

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
50 文字までの名前 (Cernere に登録できる形)で、Cernere に登録してある物だけが通る。読むことと、変わるまで待つことしかできない。提出、審査、マージ、取り下げ、報告の本文は断る。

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
