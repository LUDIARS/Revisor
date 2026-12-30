---
type: interface
title: "CLI の API"
description: "revisor コマンドのうち、サーバの API を呼ばずに自分で仕事をするもの。"
service: revisor
domain: runtime-execution
status: draft
related:
  - ./README.md
  - ../feature/db-access-boundary.md
  - ../feature/approved-push-handoff.md
  - ../feature/cloud-build-exchange.md
updated: 2026-12-25
---

# CLI の API

サーバの API を呼ぶだけのコマンドは、[db-access-boundary.md](../feature/db-access-boundary.md) の「CLI・hook が使う API」に対応表がある。
ここには、CLI のプロセスが自分で仕事をするものだけを書く。結果は終了コード (0 は成功) と標準出力で返し、`--json` があるものは
JSON を一つ出す。チェーンにするものは、子プロセスの運び方が決まるまで今の形のまま置く。

| 名前 | コマンド | 目的 | 副作用 | 答え方 | 今の期限 |
|---|---|---|---|---|---|
| `cli.push` | `push`、`push --handoff` | 作業の枝を GitHub へ送る。`--handoff` は承認を待って送る | push、台帳の更新 | チェーン (運び方は未確定)。`check` → `approval` (`--handoff` のとき) → `push` → `record` | git は 1 回 120 秒。承認の待ちは [approved-push-handoff.md](../feature/approved-push-handoff.md) |
| `cli.guard-push` | `guard-push` | pre-push hook が、送る差分の漏洩を調べる | 走査の結果を記録する | チェーン (運び方は未確定)。`register-check` → `scan` × ref の数 → `record` | git は 1 回 120 秒。サーバに届かなければ push を通さない |
| `cli.repo.divergence` | `repo divergence` | base と GitHub の差を調べる | なし (fetch だけ) | チェーン (運び方は未確定)。`repository` × 登録の数 | git は 1 回 120 秒 |
| `cli.cloud-build.request` | `cloud-build request` | 外の CI へ渡す依頼を、受渡しの場所に書く | file を作る | チェーン (運び方は未確定)。`check` → `bundle` → `write` | [cloud-build-exchange.md](../feature/cloud-build-exchange.md) |
| `cli.cloud-build.ingest` | `cloud-build ingest` | 外の結果を、依頼と照らして分類する | file を作る。拒否は終了コード 2 | 単発 | 同じ |
| `cli.cloud-build.status` | `cloud-build status` | 依頼の状態を読む | なし | 単発 | 同じ |
| `cli.version` | `version show`、`version set` | 手元の版の file を読む、書く | `set` は file を書く | 単発 | - |
| `cli.config` | `config path`、`config github-app …`、`config discord-webhook …`、`config concordia-notice-token …`、`config service-link …` (後の二つは C++ 版だけ)、`secret set` | 暗号化した設定を読む、書く | 設定を書き換える。値は標準入力で受け、出力しない | 単発 | - |
| `cli.serve` | `serve`、`dw ui` | サーバを動かす | 状態 DB を開く | 常駐 | - |
| `cli.run-worker` | `run-worker` | 審査ワーカーを動かす。サーバだけが起こす | 審査を進める | 常駐。進み具合は [local-pr.submit](./local-pr.md#local-prsubmit) に出す | - |

`secret set webhook.<name> <url>` だけは、値を引数で受ける。引数は、ほかのプロセスとシェルの履歴から見えるので、標準入力で受ける形へ
直す (`config discord-webhook set --stdin` と同じ)。

| 入力・状況 | 期待結果 |
|---|---|
| サーバが止まっている間の `push` | 登録を確かめられないので送らない。終了コードは 0 以外 |
| `guard-push` で漏洩が見つかる | 送らない。所見の場所だけを出し、値は出さない |
| `cloud-build ingest` で依頼と合わない | 終了コード 2。結果を取り込まない |
| `repo divergence` の途中で一つの fetch が失敗 | その行だけ失敗とし、ほかは続ける |
