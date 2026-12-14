# Revisor の C++ 化 (native/)

Revisor の Node 版 (`src/`、 約 283 ファイル・4 万行) を C++ に移す計画。 方針は Excubitor の
`spec/plan/native-migration.md` と同じで、 C++ は `native/` に置き、 Lapilli native を土台にし、
各段で Node 版と同じ入力を流して突き合わせる。 Node 版は最後の段まで本番で動かし続ける。

作業ブランチは `feat/cpp-rewrite`。 main へのマージ、 動いている Revisor の停止・差し替え、
Node (JS) 版の削除、 リポジトリのアーカイブは持ち主の指示があるまで行わない。

## 段

| 段 | 中身 | 完了条件 | 状態 |
| --- | --- | --- | --- |
| 0 | `native/` の土台 (CMake・C++20・Lapilli core/crypto/net/one_shot・Boost.Regex・SQLite)、 `revisor-native version` / `eval`、 parity ハーネス、 CI `native.yml` | Linux と Windows でビルドでき、 parity が走る | Linux で済 (Windows は CI 待ち) |
| 1 | 判断ロジック: leakage、 leak-exclusions (パス規則)、 praesidium/languages、 change-classification、 host-policy、 host-identifiers、 leak-exclusions (ホスト所見)、 confidential-terms。 続けて local-contracts、 review-gate、 merge-risk、 pr-disposition、 auto-merge、 human-decision、 review-plan、 complexity-comparison、 risk-reassessment | `logic-parity.mjs` で Node と一致 | confidential-terms まで済 |
| 2 | CLI クライアント (ループバック API を呼ぶコマンド全部)、 `guard-push`、 `config`、 `version`、 `push --handoff` | 偽の Revisor API 相手に要求・出力・終了コードが一致 | 未着手 |
| 3 | 状態 DB (SQLite の `revisor.db` を今のスキーマのまま)、 待ち行列、 保持期間の掃除 | `test/shared` の DB 契約テストの各ケースが C++ で通る | 未着手 |
| 4 | HTTP サーバと API (Lapilli::net)、 UI (今の HTML とスクリプトを資産として埋め込む)、 WebSocket | server / server-cli-api / ui のテストの要求に同じ応答 | 未着手 |
| 5 | 審査ワーカー、 runner、 git worktree、 登録テスト・Anatomia・Augur・codex-security・LLM の起動、 マージ・公開・リリース、 GitHub App | 本番の横で同じ PR を審査し (影運転)、 判定が一致 | 未着手 |
| 6 | Praesidium、 cloud-build、 クイズ、 ネイティブ依存の脆弱性 | C++ にするか Node の別プロセスで残すかを決めて実施 | 未着手 |
| 7 | Excubitor catalog の起動を C++ へ、 main へのマージ、 Node 版の削除 | 持ち主の指示 | 指示待ち |

## 移さないもの・形が変わるもの

- 二重書き (dual-write)、 状態コピー (state-copy)、 旧 JSON の取り込み: Postgres 移行のための仮の仕組みなので移さない。
- Augur の契約ラッパー (`contracts/`、 `contract-runtime.mjs`): 計測用なので移さない。
- codex の WSL 経路: Nexus が LLM の起動を引き受けるので移さない。
- LLM の起動: 差し替えられる口の裏で当面 Lapilli::one_shot。 Nexus の口が決まったら Nexus に頼む。
- Concordia との結合 (作者の情報、 セッションへの注入、 push-check、 チャット通知、 release-published、 リポ一覧とテストワークフローの同期): 1 つの通知口の裏に集め、 Cc の新 API が固まってから決める。
- KVS (Garnet/Redis): 後回し。

## 突き合わせ

`native/tests/parity/*.mjs` が同じ入力を Node のモジュールと `revisor-native` に流し、 結果を比べる。
段 1 の `logic-parity.mjs` は手書きの境界ケース、 追跡パス全部、 直近のコミットの差分を入力にする。

### 既知の差

| 差 | 理由 |
| --- | --- |
| 非 ASCII のホスト名 (IDNA) を許可ホストに書くと、 Node は punycode にし、 C++ は不正として拒む | Lapilli の URL パーサが IDNA を持たない。 拒む側に倒れるので緩くはならない |
| 語ファイルの JSON で同じキーを 2 回書くと、 Node は後の値、 C++ は前の値を使う。 入れ子が 256 段を超えると C++ は読込失敗 | JSON.parse と nlohmann の違い。 どちらも語ファイルでは起きない書き方 |

### Unicode

`String#toLowerCase` と `\p{L}` `\p{N}` は `native/scripts/gen-unicode-tables.mjs` が Node の Unicode
データから作った表 (`native/src/common/unicode_data.inc`) で引く。 今の表は Node 22 (Unicode 17.0)。
Revisor を動かす Node の Unicode 版が上がったら作り直す。 Σ の語末形 (Final_Sigma) も Node と同じ。

### Lapilli の JSON 読込

`lapilli::json::parse` は予算の callback を付けると要素数に対して二乗で遅くなる (23 万件の配列で
14 秒、 callback なしで 0.8 秒)。 `revisor-native eval` は試験用なので callback なしで読む。
段 4 で API の本文を読む前に Lapilli 側で直す (Lapilli へ報告する)。

### 正規表現

JS の正規表現は `native/src/common/js_regex.*` が Boost.Regex に訳す。 UTF-16 単位で照合し、
`\d` `\w` `\s` `.` `^` `$` と i フラグを JS (u フラグなし) と同じ意味に書き換える。 訳せない構文は
構築時に例外にする。 速度は Node (JIT) の数分の 1 で、 段 5 の前に見直す。
