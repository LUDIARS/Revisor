# 審査を常駐プロセスに依存させない運用

Revisor の審査を、常駐プロセスの記憶に依存させずに進める。

> 2026-12 の変更: 状態 DB に触るのはサーバとサーバが起動したワーカーだけになった
> (`db-access-boundary.md`)。CLI の投入・参照・マージはサーバの loopback API を通すので、
> **サーバが動いている必要がある**。審査の実行が短命ワーカーにあり、サーバの記憶に依存しない
> ことは変わらない。以下の「常駐バックエンド無しで CLI だけで運用できる」という記述は、
> この変更より前の形を説明している。

## なぜ

Revisor 自身や Concordia が落ちている状況で、Revisor でしか入れられない変更 (Revisor や
Concordia の復旧 PR そのもの) が詰まる。 常駐プロセスが「審査キューの記憶」を持っていたため、
サービスの生死が作業の可否を決めていた。

## 形

| 面 | 所有者 |
|----|--------|
| PR 記録 | `revisor.state.json` (既存) |
| 審査キュー | `revisor.jobs.json` (`src/job-store.mjs`) |
| 審査の実行 | 短命ワーカー `revisor run-worker` (`src/worker-command.mjs`)。サーバが起動する |
| 投入・参照・マージ | CLI (`src/local-pr-commands.mjs`) → サーバの API (`src/server-cli-api.mjs` ほか) |
| Web UI と状態 DB の持ち主 | `revisor serve` (`db-access-boundary.md`) |

キューは記憶ではなく記録にした。 投入した CLI プロセスは job を書いてワーカーの起動を
確かめたら終わってよく、審査の完了まで生き続ける必要が無い。

### SPEC-DAEMONLESS-PERSISTENT-QUEUE: 永続審査キュー

`PersistentPrReviewQueue` は job の投入・参照だけを担当し、同じヘッドの未終了 job を再利用する。
投入完了後に短命ワーカーを起こすが、起動失敗で記録済み job を失敗扱いにはしない。
同じヘッドの同時提出は state の lock 内で 1 PR にまとめる。PR 作成後、jobId の state 反映前に
投入プロセスが落ちた場合は、次の提出が既存 queued job の reporter を再実行して対応を補修する。

### SPEC-DAEMONLESS-WORKER-DRAIN: 短命ワーカー

`revisor run-worker` はキューが空になるまで審査を回して終わる。 走っている間は presence lock
(`revisor.jobs.json.worker`) を保持し、投入側はそれを見て多重起動を避ける。 取りこぼして
2 本起動しても、claim は排他なので同じ job は二重実行されない。

起動は「子が ready を名乗るまで親が待つ」。 spawn イベントは起動完了ではなく、親が先に
終了すると Windows では子ごと消える。

最後の空確認から presence lock の解放までに投入された job も取り残さない。ワーカーは
presence を解放した後でキューを再確認し、積み残しがあれば lock を取り直して drain を続ける。
解放後に投入された側は presence が無いことを見て、新しいワーカーを起動する。

**ワーカーが 1 プロセスであることは、審査が 1 件ずつという意味ではない。** drain は
拾った job を互いに待たせずに走らせる。外側の同時審査数は worker 側 scheduler が、各審査の
高価な段階の同時実行数は段階ワーカープールが決める (`review-concurrency.md`)。ここを逐次に
すると、遅いモデルレビュー 1 件が空いているテスト / Anatomia / セキュリティのワーカーを
遊ばせたまま後続を止める。

### SPEC-DAEMONLESS-QUEUE-READ-BACKOFF: キュー確認の失敗でプールを倒さない

drain の中の `jobs.state()` と `jobs.claimNext()` は DB を読むので失敗しうる
(2026-12 に SQLite の NOMEM が出た)。 失敗を drain の外へそのまま投げると、ワーカーの
`finally` が段階ワーカープールを閉じ、走っていた審査が「PR review worker pool closed.」で
巻き添えになる。 そこで次のようにする (`src/queue-read-backoff.mjs`、`src/review-job-scheduler.mjs`)。

- 失敗しても走っている審査は止めない。 間隔を 250 ms から倍々に伸ばし (上限 30 秒) 確かめ直す。
  1 回成功したら数え直す。
- 連続 20 回、 または最初の失敗から 10 分たっても直らなければ諦める。 諦めるときは、
  走っている審査が全部終わるのを待ってから `QueueReadUnavailableError` を投げる。
  キューに残った job は次のワーカーが拾う。
- 審査 1 件の実行が例外で終わったときも同じで、 新しい job は取らず、 ほかの走っている審査が
  終わってから投げる。
- 失敗ごとに `review_queue_read_failed` (warn)、 諦めたら `review_queue_read_gave_up` (error)、
  直ったら `review_queue_read_recovered` を service log に出す。 中身はどの読み取りか・
  エラーの種類 (名前・コード・SQLite のエラーコードと定型文)・連続回数・経過時間・次の待ち・
  走っている審査の数だけで、 エラーメッセージ・PR の本文・差分は出さない。

### 中断の拾い直し

常駐しないので判定が単純になる: `running` なのに保持プロセスが居ない job が、そのまま中断の
証拠になる。 時間しきい値も前回起動の記憶も要らない。 試行上限 (2) を超えたものは queued に
戻さず `failed` で終局させる — 無条件に戻すと落ち続ける job がキューに永住する。

サーバ起動時の一括再投入と 60 秒周期の auto-merge sweep タイマーは、どちらもサーバの生存に
依存する仕掛けなので撤去した。 sweep はワーカーが自分の周回の最後に 1 回行い、`revisor sweep`
から手動でも回せる。

### SPEC-DAEMONLESS-PROCESS-LOCKS: プロセス間の相互排他

state と job の read-modify-write、および base ref を進める publication は、別プロセスから
同時に走りうる。 待ちは有限 — 無期限に待つと、詰まった 1 プロセスがすべてのコマンドを
黙って積み上げ、常駐を捨てた意味が無くなる。

PR 記録と審査キューの正本は 1 つの SQLite database (`revisor.db`) にあり、read-modify-write
は `BEGIN IMMEDIATE` トランザクション (`src/revisor-db.mjs`) で直列化する。 待ち上限は
`busy_timeout` (60 秒)。 JSON ファイル + atomic rename だった頃は、外部の読み手が state を
開いているだけで rename が EPERM になり、無関係な PR の審査が巻き添えで落ちた — WAL の
database は読み手が書き手を壊せない。 旧 `revisor.state.json` / `revisor.jobs.json` は
初回オープン時に一度だけ取り込み、`.migrated` へ退避する。

publication lock とワーカーの presence lock は data ではなくプロセスの生存を表すので、
引き続き `src/file-lock.mjs` のディレクトリ作成ロックで直列化し、保持者が死んだロックは
pid 生存判定で奪う。 正常な pid の lock は処理時間だけで stale にしない。解放時は取得時の
token が一致する lock だけを消し、古い保持者の後始末が後から取得した保持者の lock を消さない。

## バイパスマージ

サービス停止中に最小限の対応で動作状況を確保するための、**CLI 限定**経路。

```
revisor pr merge <number> --bypass --reason "<なぜ審査を通せないか>"
```

- 外すのは審査「状態」のゲートだけ: `Test OK` であること、審査済みヘッドと現在ヘッドの
  内容一致。 どちらも審査基盤が動いていることを前提にした条件で、止まっている間は満たせない。
- **実 finding を出したセキュリティスキャンは通常どおり止める。** 外れるのはスキャン基盤の
  system failure だけで、これはスキャンごと落ちている状況こそがバイパスを使う場面だから。
- `--reason` は必須。 後追いレビューの対象を記録から特定できることが、この経路を許す条件。
- マージ結果には `bypassMerge` (理由・実行者・マージ時点の checkStatus・審査済みヘッド・時刻・
  後追いレビュー済みか) が付く。 通知も `bypass_merged` として通常のマージと区別する。
- CLI はサーバの CLI 専用の経路 (`POST /v1/local-prs/:id/bypass-merge`) を呼ぶ。 Web UI と
  一般のマージ経路 (`/merge`) からバイパスマージはできない。 状態 DB に触るのはサーバだけに
  なったので、 この経路もサーバが動いている必要がある (`db-access-boundary.md`)。

復旧後の後追い:

```
revisor pr bypassed                      # 後追いレビュー待ち一覧
revisor pr bypass-reviewed <number> --note "<確認結果>"
```

## 公開ワークフローの選択

org ごとに公開経路が違う。 LUDIARS は GitHub App + Release 管理 (Revisor Workflow)、
MELPOT は全 private で通常 push が通り App を入れる理由が無い (GitHub Workflow)。
どちらで送るかは登録リポジトリの `workflow` 属性で決める
(設計: `spec/plan/workflow-selection-design.md`)。

```
revisor repo list                                        # workflow 列付き
revisor repo set-workflow <owner/name> <revisor|github>
```

- 優先順は **リポ個別指定 > org 既定 > グローバル既定 (`revisor`)**。 org 既定は環境変数
  `REVISOR_ORG_WORKFLOWS` (例 `MELPOT=github`、 複数はカンマ区切り)。 誤記は既定へ落とさず
  設定エラーとして投げる — 黙って `revisor` に戻ると、 公開が理由の見えないまま保留され続ける。
- `repo register` の JSON 本文でも `"workflow": "github"` を指定できる。 未指定は「指定なし」で
  保存されるので、 後から org 既定を効かせられる。
- `workflow = "github"` は GitHub App を使わない。 登録 checkout の `origin` が指す先へ、
  その環境の git 資格情報でマージコミット (とリリースタグ) を fast-forward push するだけで、
  remote tags 照会も GitHub Release 作成も行わない。 push が失敗したら保留 (deferred) に落ち、
  ローカルマージは完結する — 後送は `revisor publish-pending` が同じ経路で再試行する。 `origin`
  は対象と一致する `github.com` の HTTPS または GitHub SSH URL だけを使う。origin が無い場合は
  対象リポジトリの HTTPS URL へフォールバックし、それ以外の origin は資格情報を渡さず設定エラーにする。
- `.revisor-version` ゲート・審査ゲート・セキュリティスキャン・タグ選定は両者で共通。

MELPOT の既存登録を移行する例:

```
revisor repo set-workflow MELPOT/PrivateGame github
```

## 入力の形

`pr submit` と `repo register` は HTTP API と同じ JSON 本文を第一級の入力にしている
(`--json-file` / `--json-stdin`)。 検証器 (`local-contracts.mjs`) を共有しないと「API では通るが
CLI では通らない」差が必ず生まれる。 日本語の title / body をシェル引数に直書きすると環境に
よって壊れるため、本文はファイル経由を正とする。

## 残っているもの

- Web UI の実行状況パネルは、サーバが段階ワーカーを持たなくなったため空の queues を表示する。
  ワーカー側の状態を UI へ出すなら、job 記録に stage 情報を持たせる必要がある。
