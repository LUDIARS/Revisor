---
type: interface
title: "サービスの状態と画面の API"
description: "生存確認、待ち行列の状態、設定、画面のページと知らせの API。"
service: revisor
domain: ui-http-boundary
status: draft
related:
  - ./README.md
  - ../feature/ui-http-boundary.md
  - ../feature/pr-list-cache.md
  - ../feature/kvs-signals.md
updated: 2026-12-25
---

# サービスの状態と画面の API

Host と画面のセッションの確認は [ui-http-boundary.md](../feature/ui-http-boundary.md) を正とする。

## service.health.read

| 項目 | 内容 |
|---|---|
| 目的 | 生きているかと、動いている版を返す |
| 口 | HTTP `GET /api/health`、`GET /health` |
| 版 | 1 |
| 認証と認可 | Host の確認だけ |
| 副作用 | なし |
| 使う相手 | `excubitor`、`concordia`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: `/api/health` は `ok, service, version`。`/health` は、それに `status, configured`。

Excubitor のカタログは、今は `/health` を見ている。`/api/health` へ寄せる ([RULE_SRE.md](https://github.com/LUDIARS/AIFormat/blob/main/RULE_SRE.md) §2)。生存確認は transport に載せない。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| HTTP 403 | 0 | Host が許可されていない | loopback から呼ぶ |
| HTTP 503 (`/health` だけ) | 1 | 設定を読めない | 設定を直す |

| 入力・状況 | 期待結果 |
|---|---|
| マージの途中 | 1 秒以内に答える。**今は、応答の糸が 4 本しかなく、長い処理が 4 つ重なると答えられない** (`native/src/server/http_server.hpp`) |
| 設定が壊れている | `/api/health` は 200、`/health` は 503 |

## review.queue.read

| 項目 | 内容 |
|---|---|
| 目的 | 審査の待ち行列と、動いているワーカーを読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/review-work`、`GET /api/review-work`、`GET /api/jobs` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: `reviewQueue` (待ちと実行中の仕事)、`workers` (枠)、`progress`。

一件の進み具合は [local-pr.submit](./local-pr.md#local-prsubmit) のチェーンで届くので、これを巡回して合否を知る使い方はやめる。`/api/jobs` は `reviewQueue` と同じ中身で、画面が移ったら要らない。**今の C++ 版の `progress` は、いつも空である** (`native/src/server/store_services.cpp`)。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| ワーカーが居ない | `workers.queues` は空の配列 |
| 審査が 200 件 | 応答は審査の入力を運ばない ([pr-list-cache.md](../feature/pr-list-cache.md)) |

## test-workflow.read

| 項目 | 内容 |
|---|---|
| 目的 | 人が動作を確かめる PR を、製品ごとに読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/test-workflow`、`GET /api/test-workflow` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: `products` (配列)。

Concordia の C++ 版は、この口を使っていない。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| 確かめる物が無い | 空の配列 |

## settings.read

| 項目 | 内容 |
|---|---|
| 目的 | 設定と、資格が入っているかどうかを読む |
| 口 | HTTPS (画面)。`GET /api/settings` |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: `settings, allowedHosts, workflowTokenConfigured, githubAppConfigured`。**鍵と token の値は返さない**。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| 資格が無い | `…Configured` が `false` |

## settings.update

| 項目 | 内容 |
|---|---|
| 目的 | 設定を保存する |
| 口 | HTTPS (画面)。`PUT /api/settings` |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | 暗号化した設定を書き換える。`workflowToken` と GitHub App の鍵の登録と削除を含む |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `anatomiaFolder` (必須) と、画面の設定の項目。`allowedHosts` は受け付けない。

応答: `settings.read` と同じ。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | 形が違う、`allowedHosts` を含む | 専用の口を使う |

| 入力・状況 | 期待結果 |
|---|---|
| `allowedHosts` を含む | 拒否し、何も変えない |
| 鍵を含む | 保存する。応答とログに値を出さない |

## settings.allowed-hosts.update

| 項目 | 内容 |
|---|---|
| 目的 | 画面を開ける Host を登録する |
| 口 | HTTPS (画面)。`PUT /api/settings/allowed-hosts` |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | 許可 Host を置き換える。すぐに効く |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `allowedHosts` (文字列の配列、必須。空で全部消す)。

応答: `allowedHosts`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | Host の形が違う | 直して送る |

| 入力・状況 | 期待結果 |
|---|---|
| 形の違う Host を含む | 拒否し、動いている一覧は変えない |

## local-pr.events

| 項目 | 内容 |
|---|---|
| 目的 | 画面が、PR の変化をすぐに知る |
| 口 | WebSocket `GET /v1/pr-events`。種別は `pull_request.created`、`pull_request.updated`、`review_work.updated`。同じ接続で、チェーンの `chain.…` ([local-pr.review](./local-pr.md#今の実装-c-版の画面の口)) も運ぶ |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり、loopback だけ |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: subprotocol `revisor-session.<印>`。`Origin` は `Host` と同じ。

応答: `{type, …}` の JSON。

途切れた間の変化は送り直さない。画面はつなぎ直したら一覧を読む。サービスどうしの知らせには使わず、チェーンの push を使う。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| HTTP 400、403、404、503 | 0 | upgrade の形、Host、`Origin`、設定 | 画面を開き直す |

| 入力・状況 | 期待結果 |
|---|---|
| PR が変わる | すべての画面へ種別が届き、画面は一覧を読み直す |
| ワーカーが書いた変化 | C++ 版では届く。ワーカーが状態 DB の表 `state_events` へ PR の番号と状態を足し、サーバーが 250 ミリ秒おきに読んで配る。Node 版には届かない |
| 知らない種別や、JSON でない文が画面から来る | 無視する。知らない `chain.…`、マスクの無いフレーム、1 MiB を超える文は、接続を閉じる |

## ui.page.read

| 項目 | 内容 |
|---|---|
| 目的 | 画面のページを開く |
| 口 | HTTPS (画面)。`GET /`、`/dashboard`、`/releases`、`/quizzes`、`/settings` |
| 版 | 1 |
| 認証と認可 | Host の確認だけ |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: HTML。起動ごとの画面用の印を埋め込む。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| HTTP 403 | 0 | Host が許可されていない | loopback から登録する |

| 入力・状況 | 期待結果 |
|---|---|
| 許可された Host | ページを返す |
| ほかの Host | 403 |
