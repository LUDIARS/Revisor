---
type: interface
title: "承認済み push の受け渡しの API"
description: "CLI が使う push handoff の台帳の API。"
service: revisor
domain: remote-publication
status: draft
related:
  - ./README.md
  - ../feature/approved-push-handoff.md
updated: 2026-12-25
---

# 承認済み push の受け渡しの API

流れと状態の意味は [approved-push-handoff.md](../feature/approved-push-handoff.md) を正とする。三つとも DB の読み書きだけで終わる。
使うのは `cli` だけで、読取にも資格を求める。push そのものは CLI のプロセスが行い、[cli.md](./cli.md) の `push` に入る。

## push-handoff.create

| 項目 | 内容 |
|---|---|
| 目的 | 承認を頼む前に、受け渡しの中身を固定して保存する |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/push-handoffs` (本文は 256 KiB まで) |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | 台帳に 1 行足す |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `handoff` (map、必須。`id` は 200 文字まで)、`sessionId`、`digest` (200 文字まで、必須)、`now` (Time、必須)。

応答: `created:真偽`。`false` は、同じ Id がもうあることを示す。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| 新しい Id | `created` は `true` |
| 同じ Id をもう一度 | `created` は `false`。中身は変えない。CLI は読み直して、`digest` が違えば止まる |

## push-handoff.read

| 項目 | 内容 |
|---|---|
| 目的 | 台帳の 1 件を読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/push-handoffs/:id` |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | なし |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `id` (必須)。

応答: `handoff` (map)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_HANDOFF_NOT_FOUND` | 0 | 台帳に無い | file の Id を確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| ある Id | 中身と状態を返す |
| 無い Id | `REVISOR_HANDOFF_NOT_FOUND` |

## push-handoff.transition

| 項目 | 内容 |
|---|---|
| 目的 | 状態を一つ進める |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/push-handoffs/:id/transition` (本文は 256 KiB まで) |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | 状態と詳細を、比べてから書き換える |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `id`、`from`、`to` (台帳の状態の語)、`detail` (map)、`now` (Time)。どれも必須。

応答: `transitioned:真`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_HANDOFF_NOT_FOUND` | 0 | 台帳に無い | file の Id を確かめる |
| `REVISOR_HANDOFF_CONFLICT` | 0 | 今の状態が `from` と違う | 読み直して、続きを決める |

| 入力・状況 | 期待結果 |
|---|---|
| `from` が今の状態 | 進める |
| 二つの CLI が同時に進める | 片方だけ成功し、もう片方は `REVISOR_HANDOFF_CONFLICT` |
