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
| 1 | 判断ロジック: leakage、 leak-exclusions (パス規則)、 praesidium/languages、 change-classification、 host-policy、 host-identifiers、 leak-exclusions (ホスト所見)、 confidential-terms。 続けて local-contracts、 review-gate、 merge-risk、 pr-disposition、 auto-merge、 human-decision、 review-plan、 complexity-comparison、 risk-reassessment | `logic-parity.mjs` で Node と一致 | 済。 risk-reassessment はストアに触れない判定だけを移し、 ロック付きの再審査サイクルと通知は段 3 でストアと一緒に移す |
| 2 | CLI クライアント (ループバック API を呼ぶコマンド全部)、 `guard-push`、 `config`、 `version`、 `push --handoff` | 偽の Revisor API 相手に要求・出力・終了コードが一致 | 済。 2a (設定の暗号化・`config`・`secret`・ループバック API の呼び出し・PR / リポ / 待ち行列の操作コマンド) と 2b (`guard-push`: 送り先リモートの解決、 送る履歴の差分とコミットメッセージの漏えい・公開できない語の検査、 判定の記録) は済。 2c (`release`・`repo notify`・`version show` / `set` / `services`・`push` (枝の公開)・`push --handoff`) も済 |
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

段 2 の `cli-parity.mjs` は偽の Revisor API (表から答える小さな HTTP サーバ) を立て、 同じ引数・
標準入力・環境で `node src/cli.mjs` と C++ の `revisor` を走らせ、 標準出力・標準エラー・終了コード・
送った要求 (メソッド、 パスとクエリ、 accept / content-type / authorization、 本文) を比べる。
`repo divergence` は一時ディレクトリに作った git リポジトリ (一致・先行・遅れ・乖離・追跡 ref なし) を
相手にする。 設定のコマンドは別々の設定ディレクトリで走らせ、 片方が書いた設定をもう片方が読み戻し、
`src/config.mjs` で復号して同じ値かを確かめる。 `@ludiars/one-shot` はリポジトリ内の
`lib/lapilli/packages/one-shot` を読み込みフックで解決するので、 手元では `npm ci` なしで走る。
`guard-push` は、 リモート (scp 形式・`ssh://`・URL の綴り違い) と追跡 ref を持つ git リポジトリに、
枝・main・タグ・削除の pre-push 行を流して比べる。 漏えいの検査に掛かる偽の秘密はテストの中で組み立てるので、
ファイル自体には含まれない。 記録の `checkedAt` は時刻なので、 形 (ISO 8601) だけを比べる。
`release` と `version services` は一時ディレクトリに置いた Excubitor カタログ (中央の services.yaml と
CRLF の断片) を読み、 health も偽の API が答える。 Node はサービスを並行に問い合わせるので、
この 2 つは要求の順序を揃えてから比べる。

`push` (枝の公開) は、 登録リポジトリ・ワークツリー・切り離された HEAD・pre-push フックのある
リポジトリを作り、 偽の API に登録を答えさせて比べる。 `github` workflow の push は
`url.<bare>.pushInsteadOf` で手元の bare リポジトリへ向け、 送った ref とフックが見た環境変数
(公開フラグ・プロンプト抑止) を比べる。 GitHub App のトークンで送る経路は api.github.com が固定なので
parity では走らせず、 資格情報がないときの文言・終了コードまでを比べる。
`push --handoff` は引き渡し JSON の検査 (キー・型・ref・SHA・64 KiB・UTF-8・BOM)、 台帳 (GET / 作成 /
遷移と 409)、 Cc の承認 (Concordia のポートは偽サーバ)、 照合 (reconcile) を比べる。 時刻と pid は
ログの形だけを比べる。

C++ の CLI はまだ移していないコマンド (`cloud-build`、 `run-worker`、 `serve`) を「native CLI へ未移植」と言って終了コード 1 で止まる。
別のコマンドへ落ちて黙って動くことはない。

### 既知の差

| 差 | 理由 |
| --- | --- |
| 非 ASCII のホスト名 (IDNA) を許可ホストに書くと、 Node は punycode にし、 C++ は不正として拒む | Lapilli の URL パーサが IDNA を持たない。 拒む側に倒れるので緩くはならない |
| `compareByBoardPriority` の作成日時の比較を、 Node は `localeCompare` (ICU)、 C++ はバイト順で行う | 同じ形の ISO-8601 文字列では順序が同じ。 形の違う文字列 (手で入れた日付など) では並びが変わりうる |
| `source_links` の URL が非 ASCII のホスト名、 または特別でないスキーム (`foo://user@host` など) のとき、 Node は解析してから「出所のメッセージではない」等で拒み、 C++ は「URL が不正」で拒む | どちらも拒む。 文言だけが違う。 Lapilli の URL パーサが IDNA と特別でないスキームの認証情報を持たない |
| `cwd` (登録テストの作業ディレクトリ) と `root_path` の絶対・相対の判定は、 動く OS の `node:path` に合わせる (Linux・macOS は posix、 Windows は win32) | parity は Linux で取る。 Windows の規則は単体テストだけで確かめる |
| PR 記録の型が崩れているとき (配列のはずの所が文字列、 `null` の要素など)、 Node は TypeError や文字単位の反復になり、 C++ は読み飛ばすか別の文言の TypeError にする | 保存される記録では起きない形。 parity の入力は欠けた項目・`null`・型違いのスカラーまでにとどめた |
| `--json-file` などの JSON が壊れているとき、 Node は V8 の SyntaxError の文言 (`Unexpected token 'x', "..." is not valid JSON` など)、 C++ は `Unexpected token in JSON at position N` / `Unexpected end of JSON input` を出す | どちらも `Error: ` で始まり終了コード 1。 V8 の文言は種類が多く、 位置だけを揃えた |
| CLI が読む設定の暗号化 blob の base64 が崩れているとき (余計な文字、 途中の `=`)、 Node の Buffer と C++ の復号は同じ読み飛ばし方をするが、 IV・タグの長さの検査で落ちる場所が違うと文言が変わりうる | どちらも復号失敗として扱い、 「could not be decrypted」系の同じ文言に包まれる |
| 語ファイルの JSON で同じキーを 2 回書くと、 Node は後の値、 C++ は前の値を使う。 入れ子が 256 段を超えると C++ は読込失敗 | JSON.parse と nlohmann の違い。 どちらも語ファイルでは起きない書き方 |

### 判断ロジックの入力

段 1 後半の関数は PR 記録・審査計画・解析結果の JSON をそのまま受け取る。 JS の値の扱い
(真偽への変換、 `??`、 テンプレート文字列での数値の書き方、 `Math.round`、 `a && b` が真偽値でなく
値を返すこと) は `native/src/common/js_ops.*` にまとめた。 parity の入力は
`native/tests/parity/decision-vectors.mjs`・`review-cycle-vectors.mjs`・`contract-vectors.mjs` が
種付きの乱数で作る架空の記録・関数スナップショット・API 本文で、 実際の PR は使わない。

`Date.parse` は外部検証の `at` (`YYYY-MM-DDT` で始まる文字列) にだけ使うので、 V8 が数値を返す
ISO 形 (`T`/`t`、 秒と小数は省略可、 `Z`/`z`/`±HH:MM`/`±HHMM`、 日は 1〜31 で月ごとの日数は見ない、
`24:00` は 0 分 0 秒のときだけ) を `iso_timestamp_parses` で手書きした。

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
