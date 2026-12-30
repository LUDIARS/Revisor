# Revisor の C++ 化 (native/)

Revisor の Node 版 (`src/`、 約 283 ファイル・4 万行) を C++ に移す計画。 方針は Excubitor の
`spec/plan/native-migration.md` と同じで、 C++ は `native/` に置き、 Lapilli native を土台にし、
各段で Node 版と同じ入力を流して突き合わせる。 Node 版は最後の段まで本番で動かし続ける。

作業ブランチは `feat/cpp-rewrite`。 main へのマージ、 動いている Revisor の停止・差し替え、
Node (JS) 版の削除、 リポジトリのアーカイブは持ち主の指示があるまで行わない。

## 段

| 段 | 中身 | 完了条件 | 状態 |
| --- | --- | --- | --- |
| 0 | `native/` の土台 (CMake・C++23・Lapilli core/crypto/net/one_shot・Boost.Regex・SQLite)、 `revisor-native version` / `eval`、 parity ハーネス、 CI `native.yml` | Linux と Windows でビルドでき、 parity が走る | Linux で済 (Windows は CI 待ち) |
| 1 | 判断ロジック: leakage、 leak-exclusions (パス規則)、 praesidium/languages、 change-classification、 host-policy、 host-identifiers、 leak-exclusions (ホスト所見)、 confidential-terms。 続けて local-contracts、 review-gate、 merge-risk、 pr-disposition、 auto-merge、 human-decision、 review-plan、 complexity-comparison、 risk-reassessment | `logic-parity.mjs` で Node と一致 | 済。 risk-reassessment はストアに触れない判定だけを移し、 ロック付きの再審査サイクルと通知は段 3 でストアと一緒に移す |
| 2 | CLI クライアント (ループバック API を呼ぶコマンド全部)、 `guard-push`、 `config`、 `version`、 `push --handoff` | 偽の Revisor API 相手に要求・出力・終了コードが一致 | 済。 2a (設定の暗号化・`config`・`secret`・ループバック API の呼び出し・PR / リポ / 待ち行列の操作コマンド) と 2b (`guard-push`: 送り先リモートの解決、 送る履歴の差分とコミットメッセージの漏えい・公開できない語の検査、 判定の記録) は済。 2c (`release`・`repo notify`・`version show` / `set` / `services`・`push` (枝の公開)・`push --handoff`) も済 |
| 3 | 状態 DB (SQLite の `revisor.db` を今のスキーマのまま)、 待ち行列、 保持期間の掃除 | `test/shared` の DB 契約テストの各ケースが C++ で通る | 済 (ストア層)。 DB の口 (`db_port`)、 `revisor-db` (meta・採番・一覧の版)、 塊の置き場 (`pull_request_blobs`、 gzip と SHA-256、 旧テキスト表の読み・移し替え)、 PR とリポジトリのストア、 待ち行列 (列と索引、 前回の審査の分離、 終わった job の要約)、 push handoff の台帳、 保持期間の掃除 (PR・待ち行列・台帳・ワーカーのログ) を移した。 `store-parity.mjs` が DB 契約と保持期間の契約の全ケースと旧 JSON の取り込みを Node・C++・同じファイルでの混在の 4 通りで流し、 一致する。 保持期間の定期実行 (`retention-schedule`)・運用者の道具 (`state-retention-tool`)・ロック付きの再審査サイクルはサーバと一緒に段 4 で移す |
| 4 | HTTP サーバと API (Lapilli::net)、 UI (今の HTML とスクリプトを資産として埋め込む)、 WebSocket | server / server-cli-api / ui のテストの要求に同じ応答 | 済。 4a (HTTP/1.1 の受け口と WebSocket の土台、 設定の settings・allowed-hosts) 済、 4b (要求の振り分け: `/v1` の API、 CLI 用の口 (`server-cli-api`)、 UI 用の `/api`、 クイズの 2 つの接頭辞、 ページと CSP、 `/health`、 WebSocket の受け入れ) 済、 4c (`http-parity.mjs` で Node の handler と突き合わせ) 済、 4d (サービスの口を実ストアにつなぐ `StoreServices`、 `services-parity.mjs` で Node の `LocalPrService` と突き合わせ) 済、 4e (UI のページを `native/scripts/gen-ui-pages.mjs` で Node の描画から `ui_pages.inc` に生成して埋め込み、 CI の `--check` で古ければ落とす。 `http-parity.mjs` のページの要求も埋め込みのページで比べる) 済、 4f の前半 (`revisor-native serve`: 実ストアと HTTP・WebSocket、 ストアのイベントの配信、 保持期間の定期実行。 `serve-parity.mjs` で `startRevisor` と突き合わせ) 済、 運用者の保持期間の道具 (`revisor-native state-retention`、 `retention-tool-parity.mjs` で `scripts/state-retention.mjs` と突き合わせ) 済。 ロック付きの再審査サイクル (`risk-reassessment.mjs`) はサーバではなく審査の結果を書く側 (`local-reporter.mjs`・`local-pr-service.mjs` の retry) で走るので、 段 5 で審査ワーカーと一緒に移す |
| 5 | 審査ワーカー、 runner、 git worktree、 登録テスト・Anatomia・Augur・codex-security・LLM の起動、 マージ・公開・リリース、 GitHub App | 本番の横で同じ PR を審査し (影運転)、 判定が一致 | 進行中 (下の「段 5 の小段」)。 段 4 から移した再審査サイクル、 サーバの審査ワーカーの起こし方・登録 checkout の確認もここで移す。 KVS の中継は後回し、 二重書きの比較は移さない (下の「移さないもの」) |
| 6 | Praesidium、 cloud-build、 クイズ、 ネイティブ依存の脆弱性 | C++ にするか Node の別プロセスで残すかを決めて実施 | 進行中 (下の「段 6 の決め事」)。 クイズと cloud-build の CLI は C++ に移して済。 Praesidium と依存の脆弱性は Node の別プロセスで残す (推奨)。 残りは本番の `revisor serve` の切替 |
| 7 | Excubitor catalog の起動を C++ へ、 main へのマージ、 Node 版の削除 | 持ち主の指示 | 指示待ち |

## 段 5 の小段

段 5 は大きいので、 下の順に下から積み、 各小段で Node と突き合わせてから次へ進む。

1. **5a git の作業層**: 外部プロセスの起動 (`process.mjs`: 時間切れ・標準入力・管理下の Git)、
   使い捨て作業領域の置き場 (`scratch-space.mjs`)、 `workspace.mjs` (差分の起点、 使い捨て worktree の
   作成と片付け、 patch-id、 autofix の目印、 ブランチの前進)、 変更の輪郭 (`review-diff.mjs`)、
   worktree の変更ロック。 `workspace-parity.mjs` が一時リポジトリに同じ操作を Node と C++ で流す。
   済: `native/src/worker/` (`process`・`workspace`) と `revisor-native workspace`。 Git の信頼設定、
   子プロセスの起動 (時間切れ・存在しないコマンド・one-shot の API キー除去と役割名の解決)、 差分の起点と
   その失敗、 使い捨て worktree の作成・中身・片付け、 patch-id、 autofix の目印、 ブランチの前進
   (update-ref・checkout 済みの ff・外部コミット・自分の autofix)、 autofix のコミット、 submodule の
   ポインタを含む変更の輪郭の 87 手順が一致。
2. **5b 外部の道具の起動**: 登録テスト (`ci.mjs` と setup・submodule の再試行・テスト環境・失敗出力・
   Augur のバス・C++ コード検査・依存の行)、 Anatomia (`anatomia.mjs`・審査ゲート・project-orphans)、
   codex-security (`security-scan.mjs`)、 LLM の起動 (`reviewer.mjs`・プロンプト・報告・codex の
   native 経路・Claude の容量判定)。 偽の実行ファイル (偽 claude / codex / anatomia / augur) を PATH に
   置き、 渡した引数・標準入力と結果の読み方を突き合わせる。 Praesidium の前段検査は段 6 の判断まで
   Node の `praesidium` を別プロセスで呼ぶ (推奨。 C++ にするかは段 6 で決める)。
   前半は済: `native/src/worker/registered_checks` (一連の流れ。 各検査は `registered_tests`・
   `augur_checks`・`cpp_code_checks`、 環境変数は `db_credentials`) と `revisor-native checks`。 登録テストの実行
   (cwd の外への脱出・データベースの資格情報の出し入れ・本番用の環境変数の除去・失敗出力の 12 KiB の
   末尾と秘密の行の伏せ字・Windows の submodule の再試行)、 setup の判定、 Augur のバスと台帳・実行の
   証拠・時間切れ、 Praesidium の前段検査、 Anatomia の C++ コード検査 (書いた行の判定)、 依存の行の
   87 手順が `checks-parity.mjs` で一致。 Node のまま別プロセスで呼ぶもの (段 6 で決める):
   Praesidium (`src/praesidium/cli.mjs`、 審査対象の環境で起動) と依存の行
   (`native/node-bridge/native-deps-check.mjs`、 ワーカー自身の環境で起動)。 Node は
   `REVISOR_NODE` (既定 `node`)、 その置き場は `REVISOR_NODE_ROOT` (既定は実行ファイルから上へ
   `@ludiars/revisor` の package.json を探す)。 既知の違い: 依存の行の橋渡しそのものが動かないとき、
   C++ は「the C++ dependency check could not be run」のエラー行を出す (Node 版は同じ過程の中で動くので
   この失敗がない)。
   後半も済: `native/src/worker/review_tools.hpp` がまとめる各ファイル (`anatomia_review`・`security_scan`・
   `codex_runtime`・`reviewer`・`review_prompt`・`review_report`) と `revisor-native review-tools`。 Anatomia (初回の
   プロジェクト解析、 PR 解析と二層ドメインの強制時の判定の保持、 プロジェクト全体の孤立数、 審査の
   前段ゲートと解析できなかったときの止め方)、 codex-security (引数・専用の状態フォルダと綴り違いの
   変数の除去・所見の取り出しと 200 文字の切り詰め・閾値の順位・終了コードの読み方・作業フォルダの
   片付け)、 LLM の起動 (用途ごとの役割名・強制モデル・codex の sandbox と WSL 経路の引数と引用・
   Claude のセッション記録からの容量判定・補助用途の容量切れ時の切り替え・失敗の分類)、 プロンプトと
   反パターン観点と審査レポートの 171 手順が `review-tools-parity.mjs` で一致。 Anatomia は今も
   Node のスクリプトなので `REVISOR_NODE` で起動する。 WSL 経路の one-shot の cli.js は
   `REVISOR_NODE_ROOT` の下の `lib/lapilli` を指す。
3. **5c 審査の流れ**: `runner.mjs` (通常の審査と部分検証)、 `review-work.mjs` の各段、 plan-advisor、
   pr-narrative、 Concordia からの作者の情報、 review-strategy、 Elegantia の反パターン、 test autofix。
   偽の道具一式で runner 全体を Node と突き合わせる。
   済: `native/src/worker/review_flow.hpp` がまとめる各ファイル (審査の構成の選び方・段ごとの進み具合・検証用テストの領域・
   test autofix の繰り返し・管制プランナー (審査モデル / Augur)・PR の解説の作り直し・Elegantia の
   反パターンの取得と 10 分のキャッシュ・Concordia の作者セッション) と `native/src/worker/review_runner`
   (`runner.mjs` の全体: 使い捨て worktree・情報流出の前段検査・Anatomia の前段ゲートと解析できない
   ときの止め方・登録テスト・test autofix のコミットとブランチの前進・単独 / 複数エージェントの審査・
   容量切れ時の反対モデルへの切り替え・審査後の再テスト・最終ゲート・部分検証・預け先経由の実行と
   進み具合の通知)。 `revisor-native review-tools` に呼び口を足し、 `review-flow-parity.mjs` が
   偽のモデル・テスト・Anatomia・codex-security・HTTP と本物の Git で 109 手順を突き合わせて一致。
   突き合わせで見つかった C++ 側の違い (Anatomia の解析結果に `changedOrphans` が無いとき Node は
   例外で前段ゲートを止めるのに C++ は通していた、 等) は C++ を Node に合わせた。
4. **5d ワーカーと結果の書き込み**: ワーカーの起動と預け先 (`worker-*.mjs`、 `review-job-scheduler.mjs`)、
   審査結果の書き込み (`local-reporter.mjs`)、 ロック付きの再審査サイクル、 retry、 段ごとの進み具合と
   落ちた審査の再開、 serve からのワーカーの起こし方、 登録 checkout の確認。
   済 (5d の前半): `native/src/worker/local_reporter` (`local-reporter.mjs` の LocalPrReporter: 受付・
   開始・段ごとの開始と通過・登録テストの開始と結果・PR の解説の反映・完走と失敗の書き込み・追い越された
   job を書かない判定・通知の順序、 `pr-lifecycle-notice.mjs` の状態通知の文面、 `retry-review.mjs` の
   再審査で何をやり直すか、 `risk-notice.mjs` のリスク通知、 `risk-reassessment.mjs` の通知を 1 回に
   する記録とロック付きの再審査サイクル)。 状態ストアは関数の口で受けるので、 突き合わせでは両側とも
   記録を取る偽のストアの上で動かし、 `local-reporter-parity.mjs` の 85 手順が一致。 絶対パスを隠す
   正規表現は Node では長さの違う後読み (`(?<=^|[\s"'(=])`) で、 Boost が受け付けないので、 同じ意味の
   長さ 1 の否定後読みに書き換えた。
   済 (5d の後半の前半): `native/src/worker/review_scheduler` (`queue-read-backoff.mjs` の待ち直し、
   `review-job-scheduler.mjs` の取り出しと並列実行・速いレーンの予約、 `worker-pool.mjs` の段ごとの
   ワーカー枠と優先度の挿入・補助レビュアーの選び方、 `review-stage-workers.mjs` の 4 つの枠)、
   `stage_child` (`worker-entry.mjs`: 段の作業を `revisor-native review-stage` の子プロセスで走らせる)、
   `review_worker` (`worker-command.mjs` の runReviewWorker・runOne、 `worker-state.mjs`) と
   `revisor-native run-worker`。 Node と同じく `REVISOR_DB_ROLE=worker` が無ければ動かない。
   単体テスト `review_scheduler_test` が Node の同名テストの場合を写す。 推奨で置いた判断:
   - 審査の job ごとに 1 本のスレッド、 段の作業ごとに 1 つの子プロセス。 Lapilli のプロセス起動は
     走っている子と話す管を持たないので、 進み具合は子が書く一時ファイルを親が 100 ms ごとに読む。
   - ローカル PR サービス (落ちた審査の再開・自動マージ) と通知の口は 5e まで空にしておく。
   - KVS は移さないので、 取り出しは 250 ms ごとにキューを見直す。
   - 起動の合図はパイプでなく、 `REVISOR_WORKER_READY_FILE` のファイルを書く。
   済 (5d の後半の後半): `native/src/worker/worker_spawn` (`worker-spawn.mjs` の ensureReviewWorker、
   `db-access-boundary.mjs` の workerSpawnEnvironment、 `persistent-queue.mjs` の預けと起こし、
   `repository-access.mjs` の登録 checkout の確認)。 `revisor-native serve` は起動時にワーカーを起こし、
   読めない登録 checkout を 1 件 1 行で出す。 ワーカーは自分のセッション (Windows では切り離した
   プロセスグループ) で動き、 出力は `<jobs>.worker.log` (所有者だけが読める、 14 日か 8 MiB で切り直す)
   へ行く。 単体テスト `worker_spawn_test` が本物の `run-worker` の起動まで確かめる (Linux・macOS)。
   預け口 (PersistentReviewQueue) はできたが、 それを呼ぶ PR の受付・再審査・昇格は 5e の
   ローカル PR サービスと一緒に serve へつなぐ。
5. **5e マージ・公開・リリース**: ローカルのマージと自動マージの実行、 準備済みマージ、 main への公開
   (git / GitHub ワークフロー / 保留中の公開)、 base の追随と載せ直し、 リリース、 GitHub App、
   Discord / Slack の通知。
   - 済み: マージ用リポジトリの準備、 base の追随と取り込み確認、 公開準備・Git 公開・ローカルの squash マージ、
     ローカル PR サービスの書き込み (登録・提出・再審査・昇格・取り下げ・中断審査の拾い直し・マージ・自動マージ)。
     `service::ReviewContext` が createReviewContext に当たり、 serve の書き込み API と `run-worker` の
     審査後の自動マージ・起動時の拾い直し・終了時の自動マージ回収をこれでつなぐ。
   - Node と違う点: serve の書き込みは状態 DB への別の接続で 1 件ずつ流すので、 マージ中は他の書き込みが待つ
     (一覧などの読み出しは待たない)。 push ガードのフックは JS ランタイムを通さず、 同じ場所にある C++ の
     `revisor` CLI の `guard-push` を直接呼ぶ。 Augur の契約ラッパーは移さない。 マージ失敗のサービスログの
     `detail` には JS のスタックが付かない。
   - 済み (通知): `worker/notices` に Discord / Slack の webhook、 Concordia のセッション注入とチャット投稿、
     PR のライフサイクル通知、 リポごとの通知先 (`discord:` / `slack:` / `concordia`)、 審査失敗の詳細、
     審査完了の通知と 1 回だけ送る記録 (completionNotice)、 暗号化した webhook 設定の読み出しを移し、
     ReviewContext の announceLifecycle・審査完了・再審査・リスク通知の口につないだ。
     `notice-parity.mjs` が同じ入力を Node と C++ に流し、 送る URL と本文・戻り値・ストアへの記録を比べる。
   - 済み (保留中の公開): `merge::publish_pending_publications` が publishPendingPublications に当たり、
     serve の POST /v1/publish-pending から ReviewContext を通して公開の直列化 (PublicationCoordinator) に乗せて走る。
     publish-parity が実 Git の保留 ref (記録なしの ref・準備済みタグ・マージ順) と台本どおりの公開で比べる。
     Node と違う点: serve の書き込みと同じ口を通るので、 後送の間は他の書き込みが待つ。
   - 済み (手動リリース): `merge::publish_manual_release` (manual-release.mjs) と公開経路の決定・
     package.json の追随・前の版からの変更集め、 `merge::ReleaseService` (release-service.mjs) を移し、
     serve の /api/releases・/v1/repositories/:name/releases・release-state・changes を ReviewContext から
     公開の直列化に乗せて答える。 GitHub App の client (installation token・Release の取得と作成) は前の小段で
     移し済み。 publish-parity が実 Git の登録 checkout で、 拒否 (枝・版・経路・漏洩)、 App 経由の atomic push と
     Release 作成、 GitHub ワークフローの通常 push、 失敗時のタグと追随 commit の巻き戻し、 サービスの一覧・初期化・
     公開・状態を比べ、 serve-parity が HTTP の口を比べる。
6. **5f 影運転**: 本番の状態 DB の写しと同じ PR を C++ のワーカーに審査させ、 判定を Node の判定と比べる
   道具と手順。 本番の横で走らせるのは持ち主の PC で、 本番の状態・枝には書かない。 走らせる日は
   持ち主が決める。
   - 済み (道具): `revisor-native shadow prepare | run | compare` (tools/shadow_command)。
     - `prepare --work DIR --pr ID... [--source-db PATH]`: 状態 DB (既定は REVISOR_DB_PATH か設定の横の
       revisor.db) を読み取り専用で開き、 SQLite の online backup で `DIR/revisor.db` に写す。 選んだ PR の
       登録 checkout を `DIR/checkouts/` に `git clone --shared` し、 head 枝を記録の headSha に置き、
       skip-worktree のファイル (.revisor-version) を写して印も付け、 写しの登録をその clone に向ける。
       マージ済みの PR は base 枝を mergeBaseSha に戻すので、 同じリポジトリから選べるのはその 1 件だけ。
       Node の記録を `DIR/baseline.json` に残し、 写しの PR から前の審査の結果を消して (再利用させない)
       強制の再審査を積む。 head の commit が消えた PR は積まずに理由を残す。
     - `run --work DIR`: 写しの待ち行列を C++ のワーカーで流す。 ReviewContext の quiet で、 通知
       (lifecycle・完了・再審査・リスク)、 GitHub からの審査 base の取り直し、 自動マージをしない。
     - `compare --work DIR`: PR ごとに checkStatus・reviewedHeadSha・ci の名前と結論・reasons の数・
       leakage と security の status を Node と C++ で比べ、 `DIR/report.json` に書く。 判定 (checkStatus)
       が違う PR があれば終了コード 3、 審査中の PR は pending と数える。
     - どのサブコマンドも REVISOR_DB_PATH / REVISOR_STATE_PATH を写しに、 REVISOR_LOG_DIR を `DIR/logs` に向け、
       SQLite だけにして KVS・二重書き・公開の変数を外す (子のステージも同じ環境を継ぐ)。 設定
       (REVISOR_CONFIG_PATH) は本番のものを読むだけ。
     - `native/tests/shadow/shadow-tool.mjs` が Node のストアで種をまいた DB と実 Git で、 元の DB と枝が
       変わらないこと、 clone の向け替え、 baseline と積んだ審査、 compare の数え方、 拒否 (空でない作業
       ディレクトリ、 不明・閉じた PR、 元の DB がない、 マージ済み PR と同じリポジトリの別の PR) を確かめる。
   - 手順 (走らせる日は持ち主が決める。 LLM の審査が実際に走るので利用量がかかる):
     1. 本番の Node 版 Revisor はそのまま動かしておく。 比べたい PR (Node が審査を終えたもの) の id を選ぶ。
     2. `revisor-native shadow prepare --work <新しいディレクトリ> --pr <id> ...` を本番の設定のある PC で走らせる。
     3. `revisor-native shadow run --work <同じディレクトリ>` で C++ の審査を流す (終わるまで待つ)。
     4. `revisor-native shadow compare --work <同じディレクトリ>` で report.json を見る。 違いは PR ごとの
        differences と、 写しの PR の記録 (reasons・reviewStages) で追う。
     5. 終わったら作業ディレクトリを消す。 clone は本番の object を共有するので、 本番の checkout で
        `git gc --prune=now` を走らせる前に消しておく。
   - 推奨: 段 6 の前に、 持ち主が選んだ 5〜10 件 (通過・差し戻し・漏洩・セキュリティ所見を含む) で
     1 回走らせ、 checkStatus が全部一致したら段 6 と本番切替の判断材料にする。

## 段 6 の決め事

推奨で置いて進め、 持ち主が別の判断をしたら変える。

- **クイズ: C++ に移す (済)**。 サーバの一部で、 移すまでクイズの経路は 503 だった。
  `native/src/quiz/` に `quiz-model` / `quiz-selection` / `quiz-material` / `quiz-prompt` (純関数と git での
  題材の読み)、 `quiz-store` (`quizzes.db` を状態の anchor の隣に置き、 表と記録の JSON は Node と同じなので
  どちらの実装も相手のファイルを読める)、 `quiz-service` (日ごと・高リスクのマージごとの生成、 中断した生成の
  後始末、 回答の採点) を置いた。 生成はサーバのプロセスの中で 1 件ずつ別スレッドで走り、 補助モデル
  (`runReviewer` の auxiliary、 読み取りのみ、 6 分) を呼ぶ。 `revisor-native serve` が `quizService` を持ち、
  `/v1/quizzes` と `/api/quizzes` が答える。 `quiz-parity.mjs` が純関数の入力例、 実 Git の題材、
  固定の時計と台本の補助モデルでのサービス (生成の成功と失敗の全種、 再試行、 マージの巡回、 中断の後始末、
  回答、 一覧) と保存された記録・補助モデルへの指示文を Node と比べ、 互いのファイルを読み合う。
  `serve-parity.mjs` は生成を起こさない範囲のクイズの要求 (一覧・拒否・巡回) を比べる。
- **cloud-build: CLI (`revisor cloud-build request / ingest / status`) を C++ に移す (済)**。 使うのは CLI だけ。
  `native/src/cli/cloud_build*.cpp` に依頼の組み立て (入力の検査と Git の head との照合、 依頼の digest)、
  受渡しのディレクトリ (outbox・requests・results・ledger.jsonl)、 結果の形の検査と分類、 run の集計を置いた。
  `cloud-build-parity.mjs` が同じコマンドを Node と C++ に流し、 出力・終了コード・受渡しディレクトリに残る
  ファイルを比べる。
- **Praesidium: Node の別プロセスのまま残す (推奨)**。 約 4.2k 行で、 審査対象のプロジェクトの環境で
  起動するもの。 C++ のワーカーは今と同じく `src/praesidium/cli.mjs` を子プロセスとして起こす。
- **ネイティブ依存の脆弱性 (OSV の照会): Node のまま残す (推奨)**。 cloud-build と合わせて約 1.2k 行。
  Anatomia のために Node は実行時の依存として残るので、 C++ からは今の橋渡しで呼ぶ。

## Node 版 main の変更の取り込み

feat/cpp-rewrite に main を merge したら、 Node 側の変更を同じ枝で C++ にも入れる。

- 12/15 の分: 設定 `mergeRepositoriesRoot` と環境変数 `REVISOR_MERGE_REPOSITORIES_ROOT` (merge repository の
  置き場。 `revisor`・`revisor-native serve`・`run-worker` が起動時に設定を環境へ写し、 登録テストの環境からは外す。
  影運転は作業ディレクトリの `merge-repositories` に固定する)、 登録の `review_checkout: sparse`
  (`worker/review_checkout.cpp`。 審査用 worktree・ベースへの載せ替え・提出時の試し載せ替えが、 差分のある
  ファイルとリポジトリ直下だけを書き出す)、 `isQuizDate` の無効な日付 (Node も 400 になり、 既知の差から外した)。
  Praesidium と OSV 照会の sparse 対応は Node 側の変更がそのまま効く。 `workspace-parity`・`merge-parity`・
  `contract-vectors`・`quiz-parity`・`checks-parity`・http の設定の要求に入力例を足した。

## 移さないもの・形が変わるもの

- 二重書き (dual-write)、 状態コピー (state-copy)、 Postgres の口: Postgres 移行のための仮の仕組みなので移さない。 C++ は SQLite だけを開き、 `REVISOR_DB` が postgres / dual を指すと RevisorError で止まる。 旧 JSON (`revisor.state.json` / `revisor.jobs.json`) の取り込みはストアを開く道の一部なので移した。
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

段 3 の `store-parity.mjs` は `test/shared/revisor-db-contract.mjs` と `revisor-retention-contract.mjs` の
各ケースと、 旧 JSON の取り込み・ワーカーのログの回し方を手順の並びに書き直し、 Node のストア (同じプロセス) と
`revisor-native store` (1 行 1 JSON のやりとり) に流す。 1 ケースを新しい DB ファイルで 4 回 (全部 Node、
全部 C++、 Node と C++ を交互に開く、 C++ と Node を交互に開く) 走らせ、 手順ごとの結果 (例外は name と message)・
onEvent の中身と、 最後の DB (sqlite_master をそのまま、 各表の行を rowid 順、 塊は解凍した本文とハッシュ) を比べる。
時計と id はハーネスが持ち、 C++ は 1 回ごとに問い合わせるので、 同じファイルを開いた Node と C++ が同じ時計と採番を使う。
契約の日付は 2026 年から 2031 年へずらし、 2029 年より前の ISO 時刻は壁時計 (保持期間の印) として形だけを比べる。
並行の書き手のケース (Promise.all) は手順を順に流す。 手元で sqlite.org から取れないときは
`-DREVISOR_NATIVE_SYSTEM_SQLITE=ON` でシステムの SQLite と zlib を使ってビルドできる (CI とリリースは固定版を使う)。

段 4 の `http-parity.mjs` は、 `createRequestHandler` / `createUiRequestHandler` を叩く Node のテスト (`test/server*.test.mjs`、 `ui-server-*.test.mjs`、 `external-verification.test.mjs`) と、 それらが通らない経路を足した `native/tests/parity/http/cases.test.mjs` を、 handler を包む読み込みフック付きで走らせる。 包みは要求ごとに、 Node の handler が呼んだサービス (待ち行列・ワーカー・差分・PR とリポジトリ・リリース・クイズ・台帳) の呼び出しと結果を記録し、 設定ファイルを要求の前に戻してから、 同じ要求を HTTP/1.1 のバイト列で `revisor-native serve-bridge` に送る。 C++ 側が尋ねるサービスの呼び出しには記録から答え、 呼び出しの名前と引数の並び、 状態コード、 ヘッダ (date・connection・content-length・keep-alive・transfer-encoding を除く)、 本文、 要求の後の設定 (settings・allowed-hosts・workflow token・GitHub App) を比べる。 `bypass-reviewed` の `reviewedAt` のような「今」の時刻は、 比べる時点から 1 分以内の ISO 時刻を同じ印に置き換えて比べる。 テストは Node の応答を突き合わせが終わってから受け取るので、 テストの後始末が突き合わせと競らない。 WebSocket (`/v1/pr-events`) は `http/websocket.mjs` が本物のソケットで、 node:http に `pr-websocket.mjs` を付けたサーバと serve-bridge に同じバイト列を送り、 拒否の応答 (パス・ループバック・Host・Origin・サブプロトコル・鍵・版・メソッド・設定が読めないとき)、 101 の応答、 配信したイベントのフレーム、 ping への pong、 close を比べる。

段 4d の `StoreServices` は、 サーバが尋ねるサービスのうち状態 DB だけで答えられるもの (PR とリポジトリの一覧・取得、 判断を通した PR、 リファクタリングの提案、 テストの成果物、 審査レポート、 外部検証の記録、 通知先の更新、 ストアの更新、 待ち行列の状態、 ワーカーの状態ファイル、 push handoff の台帳) を実ストアで答える。 PR とリポジトリの一覧は Node と同じく、 一覧の版と設定が変わらない間は同じ結果を使い回し、 その同一性を identity として返す (UI の ETag と応答の使い回しが同じ所で切れる)。 `services-parity.mjs` は Node のストアで種の DB を作って 2 つに写し、 片方を Node の `LocalPrService`・`JobStore`・`createReviewWorkView`・`PushHandoffStore`、 もう片方を `revisor-native services` (1 行 1 JSON) につないで同じ呼び出しを並べ、 値と例外 (name・message・status・body)、 「今」の時刻、 一覧の同一性 (Node が同じ配列を返したら C++ も同じ identity) を比べる。 git・審査の実行・リリース・クイズを要る呼び出しは段 5 で移すまで「<名前> is not available in the native server yet.」で失敗する。

段 4e の UI のページは、 Node の `render*Page` を仮のセッショントークンで描いた HTML を `native/src/server/ui_pages.inc` に文字列の断片として持ち、 C++ が要求ごとに本物のトークンへ置き換える。 トークンは base64url なので、 nonce 属性にも JSON の文字列にもそのまま入り、 置き換えた結果は本物のトークンで描いた HTML と同じバイトになる (生成のスクリプトが別のトークンで描き直して確かめる)。 `src/ui-*` を変えたら `node native/scripts/gen-ui-pages.mjs` で作り直す。 CI は `--check` で生成物が今のページと違えば落ちる。

段 4f の `revisor-native serve [--port N]` は、 状態 DB の持ち主としてストアと待ち行列を開き、 127.0.0.1 で API・CLI 用の口・UI のページ・`/v1/pr-events` を受け、 ストアの PR のイベントを WebSocket へ配り、 保持期間の掃除を起動の 1 分後と 6 時間ごとに走らせる (1 回に移す塊は 20 バッチまで、 VACUUM はしない、 ワーカーが居なければワーカーのログを回す)。 ポートを渡さなければ Excubitor のカタログから読む。 `serve-parity.mjs` は Node のストアで種の DB を作って 2 つに写し、 `startRevisor` と `revisor-native serve` を本物のソケットで並べて、 ページ・一覧・詳細・外部検証の書き込み・通知先の更新・認可の拒否の応答と、 書き込みで WebSocket に届く PR のイベントを比べる (セッショントークン・ポート・「今」の時刻は印に置き換える)。 段 5 まで、 C++ のサーバは審査ワーカーを起こさず、 登録 checkout の読み取りの確認も、 KVS からの中継も、 二重書きの比較もしない。 本番の `revisor serve` を C++ に替えるのは段 6 で、 それまで本番は Node のまま。

段 6 の `quiz-parity.mjs` は 3 つに分けて比べる。 純関数 (問題の検証、 公開する形、 回答の検証と採点、 日付と JST の日、 日ごとのリポジトリ順と機能文書の選び方、 マージのクイズの候補、 指示文と返答の読み) は手書きの境界ケースを Node と `revisor-native quiz` に同じく渡す。 題材 (日ごと・マージごと) は一時リポジトリを Git で作って両側に読ませる。 サービスは固定の時計・台本の補助モデル・連番の id で `QuizService` と C++ を別々の `quizzes.db` の上で同じ順に動かし、 応答・保存された記録・補助モデルへの指示文・ログを比べ、 最後に互いの DB を読み合う。 生成の結果は ready、 no_material、 model_failed、 unparseable_reply、 invalid_shape、 leakage、 internal_error、 interrupted の全部に一度は届く。

段 6 の `cloud-build-parity.mjs` は一時リポジトリと、 側ごとの受渡しディレクトリを用意し、 依頼 (成功、 必須の欠け、 入力の方針で拒む名前・パス、 作業ツリーが head と違う・追跡外・無いファイル、 シャード・番号・リポジトリ・run・OS・アーキテクチャ・ツールチェーン・有効時間の不正、 発行済み)、 取り込み (合格・失敗・未実行、 同一の再送と食い違う再送、 未知の依頼、 digest・nonce・head・環境・ログ・時刻・テストの組の不一致、 形の不正と日時の書き方の各種)、 集計 (complete・partial・failed・unknown、 壊れた ledger の行) を両方に流す。 nonce と発行時刻は乱数と時計なので伏せ、 代わりに各側が出した digest をその側が保存した依頼と結果から Node の `digestOf` で計算し直して確かめる。 取り込む結果はその側の依頼 (nonce・digest・発行時刻) から作る。

C++ の CLI はまだ移していないコマンド (`run-worker`、 `serve`) を「native CLI へ未移植」と言って終了コード 1 で止まる。
別のコマンドへ落ちて黙って動くことはない。

### 既知の差

| 差 | 理由 |
| --- | --- |
| `GET /api/health` に C++ は `ok` / `service` / `version` を返し、 Node は 401 か 404 を返す | AIFormat `RULE_SRE.md` §2 の決まったパス。 新しく足すのは C++ 版だけ。 `/health` は両方で同じ答え |
| 非 ASCII のホスト名 (IDNA) を許可ホストに書くと、 Node は punycode にし、 C++ は不正として拒む | Lapilli の URL パーサが IDNA を持たない。 拒む側に倒れるので緩くはならない |
| `compareByBoardPriority` の作成日時の比較を、 Node は `localeCompare` (ICU)、 C++ はバイト順で行う | 同じ形の ISO-8601 文字列では順序が同じ。 形の違う文字列 (手で入れた日付など) では並びが変わりうる |
| `source_links` の URL が非 ASCII のホスト名、 または特別でないスキーム (`foo://user@host` など) のとき、 Node は解析してから「出所のメッセージではない」等で拒み、 C++ は「URL が不正」で拒む | どちらも拒む。 文言だけが違う。 Lapilli の URL パーサが IDNA と特別でないスキームの認証情報を持たない |
| `cwd` (登録テストの作業ディレクトリ) と `root_path` の絶対・相対の判定は、 動く OS の `node:path` に合わせる (Linux・macOS は posix、 Windows は win32) | parity は Linux で取る。 Windows の規則は単体テストだけで確かめる |
| PR 記録の型が崩れているとき (配列のはずの所が文字列、 `null` の要素など)、 Node は TypeError や文字単位の反復になり、 C++ は読み飛ばすか別の文言の TypeError にする | 保存される記録では起きない形。 parity の入力は欠けた項目・`null`・型違いのスカラーまでにとどめた |
| `--json-file` などの JSON が壊れているとき、 Node は V8 の SyntaxError の文言 (`Unexpected token 'x', "..." is not valid JSON` など)、 C++ は `Unexpected token in JSON at position N` / `Unexpected end of JSON input` を出す | どちらも `Error: ` で始まり終了コード 1。 V8 の文言は種類が多く、 位置だけを揃えた |
| CLI が読む設定の暗号化 blob の base64 が崩れているとき (余計な文字、 途中の `=`)、 Node の Buffer と C++ の復号は同じ読み飛ばし方をするが、 IV・タグの長さの検査で落ちる場所が違うと文言が変わりうる | どちらも復号失敗として扱い、 「could not be decrypted」系の同じ文言に包まれる |
| `pull_request_blobs` の gzip の本文 (`body`・`stored_bytes`) は Node と C++ で違うバイト列になる | Node は Chromium の zlib、 C++ は zlib 1.3.1。 解凍した本文・SHA-256・`raw_bytes` は同じで、 どちらの側も相手の書いた塊を読める |
| PR 一覧の並べ替えの `localeCompare` を、 C++ は ASCII の範囲で ICU の順に合わせ、 非 ASCII はコードポイント順にする | リポジトリ名・作成日時は ASCII。 非 ASCII の名前があると並びが変わりうる |
| 塊の id が文字列でない記録 (数値の id など) は、 C++ が文字列にしてから読み書きする | 保存される記録の id は常に文字列 |
| ワーカーのログの先頭行の時刻は、 C++ は `toISOString` の形 (`YYYY-MM-DDTHH:MM:SS(.sss)Z`) だけを読み、 他の形はファイルの作成時刻 (取れなければ更新時刻) に落ちる | 先頭行は Revisor 自身が `toISOString` で書く。 作成時刻は Linux では statx、 Windows では作成日時を使う |
| JSON の文字列に対になっていないサロゲートがあると、 Node は `\udxxx` のまま書き、 C++ は U+FFFD に置き換える | nlohmann::json が UTF-8 しか持たない。 保存される記録では起きない |
| 語ファイルの JSON で同じキーを 2 回書くと、 Node は後の値、 C++ は前の値を使う。 入れ子が 256 段を超えると C++ は読込失敗 | JSON.parse と nlohmann の違い。 どちらも語ファイルでは起きない書き方 |
| HTTP の応答本文を、 C++ は Content-Length 付きで送り、 node:http は chunked で送る | 本文は同じ。 parity は content-length と transfer-encoding を比べない |
| `new URL` が受け付けない Host・URL の要求に、 C++ は 400 `{"error":"Invalid URL"}` を返す。 Node は handler の Promise が拒否されたまま応答を書かない | Node 側は応答のない接続が残るだけで、 利用者に意味のある挙動ではない |
| 2 MiB を超える要求本文を、 C++ は受け口で 413 にして接続を閉じる。 Node は読みながら 64 KiB を超えた所で「Request body is too large.」の 400 にする | 64 KiB から 2 MiB までは両方とも同じ 400。 大きな本文を受けるルートはなく、 メモリを守る側に倒した |
| C++ のサーバは KVS (Redis など) を読まない。 ワーカーの状態はワーカーの状態ファイルだけから読み (ワーカーのロックが握られているときだけ)、 審査の進み具合 (`reviewWorkers.progress`) は空で返す | KVS は後回し (「移さないもの」)。 1 台のホストで動く今の構成ではワーカーの状態ファイルが同じ内容を持つ |
| 同じミリ秒に作られたクイズ同士の一覧の順は、 Node も C++ も SQLite の実行計画で決まり、 決まった順はない。 CI の Node 24 の SQLite は kind 付きの一覧で C++ と逆の順を返した | `ORDER BY created_at DESC` だけで並べる点は同じ。 突き合わせはマージクイズの作成時刻をずらして比べる |
| クイズの生成は、 Node では同じプロセスの非同期処理、 C++ では 1 件ずつの別スレッドで走る。 C++ は要求への応答が記録を読み終えてから生成を始めるので、 応答の status は Node と同じく generating になる。 1 回の掃引で始まる 2 件の生成が補助モデルを呼ぶ順は、 C++ では決まっていない | Node の await の位置と同じ見え方に合わせた。 突き合わせは同時に走る生成に同じ返答を渡し、 呼び出しとログを順不同で比べる |
| クイズの生成は、 C++ では同時に 2 件までで、 残りは始めた順に待つ。 Node は始めた数だけ同時に補助モデルを呼ぶ | 掃引を続けて呼ぶと、 補助モデルの呼び出しが重なり続ける |
| 提出・再審査は、 C++ では head の確認と待ち行列への記録だけで答える。 マージ用の複製の用意・審査のベースの更新・衝突の確認は、 ワーカーが審査の前に行う (`LocalPrService::prepare_queued_review`)。 Node は、 どれも済ませてから答える。 衝突した提出は、 Node では応答がすでに `action_required`、 C++ では `queued` で答えた後に `action_required` になり、 完了の知らせが届く | clone と fetch は 300 秒まで待つ。 その間、 提出した側は結果が分からないまま時間切れになる |
| 書き込みとリリースの呼び出しは、 C++ では 4 つの列 (提出、 取り下げ、 読取、 マージとリリース) に分け、 列ごとに別の DB 接続で 1 件ずつ進める (`service/review_lanes.*`) | Node は 1 本のイベントループの上で待ち時間が重なる。 C++ で 1 つの錠にまとめると、 マージの間、 提出も止まる |
| 失敗の応答に、 C++ は種類の `code` を足す (`common/failure_code.hpp`)。 `error` の文と 400 は Node と同じ | 呼ぶ側が文章で分けずに済む。 文を直しても分類が変わらない |
| 審査とマージの結果を、 C++ は Concordia の `POST /v1/revisor/notices` へも送り、 届くまで送り直す (`worker/concordia_notices.*`、 表 `concordia_notices`)。 鍵 (`revisor config concordia-notice-token set --stdin`) が無ければ溜めも送りもしない。 Node はこの口へ送らず、 表も読まない | Concordia の C++ 版は、 これまでの送り先 (`/v1/sessions/:id/inject`・`/v1/chat`) を持たない |
| サービス間の接続 (Celeritas) を、 C++ は `revisor config service-link set --stdin` で設定したときだけ開き、 `local-pr.list`、 `local-pr.read`、 `local-pr.report.read`、 `local-pr.submit`、 `local-pr.review`、 `local-pr.merge`、 `local-pr.promote`、 `local-pr.close`、 `local-pr.verification.record`、 `repository.list`、 `repository.changes.read`、 `service.version.read`、 `state.wait` を受ける (`native/src/wire/`、 表 `service_chains`、 `service_chain_jobs`、 `service_chain_requests`)。 Node にこの口は無く、 `config service-link` も知らない | 新しい口は C++ 版だけに足す (`spec/interface/service-link.md`)。 設定が無ければ動きは同じ |
| 変わるまで待つ口と、 審査の版の付いた一覧を、 C++ は同じ PC だけの `GET /v1/state/wait` と `GET /v1/state/local-prs` でも鍵無しで返す (`native/src/wire/state_http.*`)。 Node はこの道を持たず 404 を返す | 同じ PC の Concordia のワーカーは Cernere に登録しないので、 サービス間の接続を使えない (`spec/interface/local-pr.md`) |
| Augur の保証を、 C++ は `POST /v1/local-prs/:id/verification` でも workflow token で受ける。 `/api` の口と同じ検証と応答 | `/api` の口は画面の印 (起動ごとに変わる) が要り、 ほかのサービスからは呼べない |
| `POST /api/local-prs/:id/retry` の本文に `ctx` があると、 C++ は審査をステートフルプロセスチェーンとして返し、 `GET /api/chains/…` で続きを読める (`native/src/chain/`、 表 `review_facts` と `review_chains`)。 Node は `ctx` を読まず、 2 つの表も使わない | 新しい口は C++ 版だけに足す (`spec/interface/local-pr.md`)。 `ctx` の無い要求の答えは同じ |
| 審査ワーカーが書いた PR の変化も、 C++ は `/v1/pr-events` へ流す (`store/event_feed.*` の表 `state_events` を、 `server/worker_event_relay.*` が 250 ミリ秒おきに読む)。 Node は、 サーバが自分で書いた変化だけを流す | 審査の開始と判定はワーカーが書くので、 開いたままの画面には届いていなかった |
| `GET /api/local-prs/:id` は、 C++ では動いている審査のチェーン (`reviewChain`) を足し、 `/v1/pr-events` は `chain.read`・`chain.cancel` にも答える。 画面 (`src/ui-pr-chains.mjs`) は両方の版で同じで、 `reviewChain` の無い Node 版ではこれまでの表示になる | 新しい口は C++ 版だけに足す (`spec/interface/local-pr.md`) |
| 画面からの WebSocket のフレームは、 C++ ではマスクの無いもの・予約ビット・1 MiB 超を断って接続を閉じる (`server/websocket_reader.*`)。 Node は画面からの文を読まない | 画面の文を読むようになったので、 RFC 6455 の形に限る |
| 段の開始と検査ごとの進み具合を、 C++ は PR の記録と報告へ書く。 Node は書かない | Node のワーカーは審査の要求に `jobId` を入れないので、 今の審査かどうかの照合 (`isCurrent`) が必ず外れ、 進み具合だけが捨てられていた。 C++ は要求に `jobId` を入れる (`worker/review_worker.cpp`) |
| 状態 DB を開くとき、 C++ は同じプロセスがもう開いているファイルを SQLite の外から読まない (`store/db_port.cpp` の `read_header_unless_open`)。 Node は毎回、 旧 JSON かどうかを見るために開いて閉じる | POSIX では、 同じプロセスがそのファイルを閉じると SQLite の錠まで外れ、 ほかのプロセスが WAL を消せてしまう (「file is not a database」)。 Windows では起きない |
| サーバを止めるとき生成が走っていると、 C++ はストアを閉じずにプロセスを終える (SQLite の journal がコミット済みの書き込みを守る)。 その生成は次の起動の後始末で interrupted になる | Node でもプロセスの終わりで生成は消え、 同じ後始末になる |
| cloud-build の結果の日時 (`startedAt`・`finishedAt`) を、 C++ は ISO の書き方 (`YYYY[-MM[-DD]][THH:mm[:ss[.s…]]][Z|±HH:mm]`、 ±6 桁の年) だけ読み、 時差の無い日時は Node と同じく地方時とする。 V8 の `Date.parse` が ISO の外で受ける書き方 (`Dec 14 2026` など) は C++ では形の不正 (invalid_shape) になる | 実行側には ISO で書くよう求めている。 読めない側に倒れる |
| cloud-build の結果の取り込みで、 保存された依頼か ledger の行が手で壊されている (環境が無い、 行が `null`) と、 Node は TypeError で止まり、 C++ は欠けた値として比べ続ける | 両方とも Revisor が書いたファイルで、 壊れていれば digest で先に弾かれる |
| クイズの記録の日時を、 C++ は ISO の日付と Z / ±HH:MM 付きの日時だけ読む。 Node の `Date.parse` が受けるほかの書き方 (地方時など) は読めない日時として扱う | Revisor が書く日時は常に `toISOString` の形 |
| `revisor-native serve` は KVS からの PR の変化の中継と二重書きの毎晩の比較を持たない | KVS の中継は後回し、 二重書きの比較は移さない。 本番を替えるまでは Node の `revisor serve` が持つ |
| ワーカーが起きたことを、 Node は IPC の ready、 C++ は環境変数 `REVISOR_WORKER_READY_FILE` が指すファイルで知らせる | Lapilli に IPC が無い。 待つ時間 (15 秒) と、 間に合わないとき・先に終わったときの文言は同じ |
| 段の作業は、 C++ では作業ごとに新しい子プロセスを起こす。 Node は枠ごとに fork した子を使い回す | Lapilli に走っている子と話す管が無い。 作業は数分かかるので起動の費用は小さく、 1 つの段が落ちてもその作業だけが落ちるのは同じ |
| 段の作業の進み具合は、 C++ では子が書くファイルを親が 100 ms ごとに読むので、 届くのが最大 100 ms 遅れる | 同上。 届く順は同じ |
| `revisor-native state-retention --now` は ISO の日付だけ (UTC) か、 Z または ±HH:MM の付いた日時だけを受ける。 Node の `Date.parse` が受ける地方時の日時やほかの書き方は「--now must be an ISO time.」で拒む | 地方時の解釈を道具に持ち込まないため。 運用の手順は Z 付きの時刻で書く |
| 審査ワーカーが起こす子プロセスの出力は、 C++ では標準出力・標準エラーそれぞれ 512 MiB で打ち切り、 超えたら失敗にする。 Node は上限なしで溜める。 子が入力を読まずに閉じたときの書き込み失敗も、 C++ は失敗に数えない (Node は `stdin write failed` を足して失敗にする) | 審査で読む出力はどれも数 MiB に収まる。 入力を読まずに閉じる子は終了コードで失敗が分かる |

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
