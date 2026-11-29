---
type: feature
title: "service-bootstrap — managed listener location resolution"
description: "Excubitor管理起動では集積catalog由来の注入ポートをRevisor自身のlistenerへ適用し、直接CLI起動では中央catalogへfallbackする起動境界。catalogデータの所有や業務domain分類は行わない。"
service: revisor
domain: service-bootstrap
tags:
  - service-startup
  - excubitor
  - port-resolution
status: implemented
related:
  - ../architecture.md
updated: 2026-11-27
---

# service-bootstrap — managed listener location resolution

Revisorのmanaged processを起動する際、listenerの位置はExcubitorが集積したcatalogを
正本とする。Excubitorはbase catalog、per-repository fragment、auto catalogを集積し、
service codeから導出した `<CODE>_PORT` を子process環境へ注入する。Revisorは自分の
service codeに対応する `REVISOR_PORT` を読み、そのポートでのみlistenする。

この責務はcatalog fragmentそのものをapplication domainへ帰属させるものではない。
fragmentは運用設定であり、このdomainが所有するのは、管理processの起動入力を検証して
listenerへ渡すproduction codeの境界だけである。

## 解決順序

1. `REVISOR_PORT` が存在すれば、1..65535の10進整数として検証して採用する。
2. 変数が存在しなければ、直接CLI起動との互換性のため、上位workspaceにある
   `Excubitor/catalog/services.yaml` から従来どおり解決する。
3. 注入値が存在するが不正な場合はfallbackしない。Excubitorとlistenerの認識が違う
   状態で起動成功に見せず、明示的に失敗させる。

この順序により、private serviceの登録を公開base catalogへ重複記載せず、repositoryが
所有するfragmentだけでExcubitorの監視・再起動とRevisorのlisten先が一致する。

`resolveManagedServicePort` がこの順序の正本であり、`cli.mjs` の `serve` だけがRevisor
自身のlistener解決に使う。同居serviceへの接続先 (`resolveServicePort` /
`resolveServiceLoopbackUrl`) は引き続き中央catalogから解決し、このbootstrap責務と混ぜない。

## 登録checkoutの読み取り確認

### SPEC-SERVICE-REGISTERED-CHECKOUT-ACCESS: registered checkout readability

listen後、中断レビューの復旧に続けて、登録済み全repositoryの `root_path` を1回だけ
`rev-parse` で開く。読めないものは1件1行でstderrへ名指しする。所有者の汚染・移動・
削除・`.git` の破損は、これまで「そのrepositoryをマージしようとした瞬間」に初めて
失敗として現れていた。起動時に出しておけば、マージ待ち行列が止まる前に気付ける。

この確認は best-effort であり、確認自体が失敗しても起動は止めない。状態も書き換えない
(読めないrepositoryのPRを自動でfailにはしない)。

## 拠点への自動導入

### SPEC-SERVICE-SITE-BOOTSTRAP: Excubitor site bootstrap hooks

Windows 本社以外の拠点 (GROMAC の macOS、Linux 実行環境) でも Revisor を動かせるよう、
Excubitor の `bootstrap` 操作 (Excubitor `spec/feature/service-bootstrap.md` の
SPEC-SERVICE-BOOTSTRAP) が要求する root manifest `excubitor.bootstrap.json` と 3 つの入口を持つ。
Excubitor が clone・操作履歴・起動を、Revisor が依存導入と準備を担う。

- `scripts/site/setup.mjs` (引数なし・非対話・再実行可): 記録済みの `lib/lapilli` submodule を取得し、
  `npm ci` で依存を入れ、`scripts/check-syntax.mjs` で全モジュールを構文確認する。shell を介さず、
  npm は実行中 Node に同梱の `npm-cli.js` を Node で起動する (Windows の `.cmd` shim を避ける)。
  git は Windows では managed Git (`managed-git-runtime.md`) だけを使い、未導入なら導入せず失敗する。
  他 OS は PATH の `git`。設定ファイル・master key の作成、repository 登録、OS パッケージ導入、
  サービス起動は行わない。
- `scripts/site/export-data.mjs` / `import-data.mjs`: Revisor の状態は拠点固有 (その端末の
  master key で暗号化した秘密、その端末の checkout を指す登録と PR 記録) なので拠点間で移行しない。
  両入口は空の bundle を成功扱いせず、非 0 で明示的に拒否する。import は既存設定に触れない。
  移行先の拠点では repository を改めて登録する。

導入の前提:

- Excubitor の bootstrap は catalog の `autostart: false` を要求するため、Revisor catalog は
  `autostart: false` とする。本社 (Windows) は Excubitor の拠点別上書き
  `service_prefs.autostart=true` (`PUT /api/v1/services/revisor/autostart-pref`) で常駐させる。
  上書きは catalog 変更より先に本社へ設定する (2026-11-29 設定済み、neco 承認)。上書きを外すと
  本社の Revisor は Excubitor 再起動後に自動起動しなくなる。
- 新しい拠点では setup 完了後に Excubitor の start で起動し、常駐させる拠点だけ同じ上書きを設定する。
- Windows 以外での `serve`・審査・マージの実機確認は未実施。Codex の sandbox 引数と
  `REVISOR_RUNTIME=wsl` は OS で分岐済みだが、拠点ごとの CLI 認証は導入時の確認項目とする。
