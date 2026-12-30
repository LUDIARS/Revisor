---
type: feature
title: "投機的なテスト実行を CI ランナー内で管理する"
description: "固定された Augur の検査計画を非同期に実行し、先行作業の判断と実行証拠を分ける。"
service: revisor
domain: runtime-execution
status: draft
related:
  - ./plan-execution.md
  - ./cloud-build-exchange.md
---

# 投機的なテスト実行

## 適用範囲

対象は、承認済み CI で既にチェックアウトされた専用の作業ツリー。
CI の管理側で `revisor-native plan-run` を子として起動し、標準出力の先頭行を読んで
候補作業を継続できる。管理側はそのプロセスを監視し、終了と最終行も必ず回収する。
既存の Linux native CI では CTest がこの入口の合成回帰を実行する。

この入口にはテストの配置権限も公開権限もない。Augur の
[ExecutionPlan v1](https://github.com/LUDIARS/Augur/blob/8c5c4d4713a608cd981a571bc950785c30a66bd4/spec/interface/execution-plan.md)
は cloud が常に false のため、CI 自身のローカルバスで実行可能な単位だけを扱う。
別ホストへの送信、外部ランナーの起動、wrapper、GPU、任意の停止コマンドは扱わない。
[cloud-build](./cloud-build-exchange.md) の正規化と digest を再利用する。
同契約の executor-reported 結果に合格を与える経路はない。

管理側は、既存の登録・許可・事前検査を通過した入力だけに独立してチケットを発行する。
チケットと pool は PR の作業領域の外で、テストから書けない信頼済みの領域に置く。
この CLI はチケットを自己署名も認証もしない。入力の digest は転記や混在の検出用。
信頼できる発行元、環境版、資源上限、実行先の分離やテスト終了時の子孫回収を保証できない
環境では運用しない。承認のない PR が置いた plan やチケットをそのまま起動しない。
CI の実行主体に発行権やマージ資格を追加しない。

## 管理側の順序

1. Augur の `tests exec-plan` で対象の全 bundle を一度に渡す。同じテストの和集合、
   依存・後始末、順序、実行宣言の変更、履歴による分類は Augur が決める。
   対象と必須一覧を選択の正本と照合し、ホストの方針と base の台帳・設定を固定する。
2. 以下の前半を起動する。最初の JSON 行は pending。
   `prediction=continue` の場合に限り、破棄できる候補作業を進める。
   `uncertain`、`hold`、応答の欠落、壊れた応答の場合には先行させない。
   同期的な計画作成や LLM 待ちを 1 秒の区間に入れない。目標は計画受付から 1 秒。
   読込みや Git 照合が長引いたら 850 ms で uncertain を返す。呼出し側も 1 秒で打ち切る。
3. 実行中は Revisor が既存の PlanScheduler と PlanExecutor を動かす。
   `awaiting_seal` を受けてから、同じ計画と専用の出力先を Augur に渡す。
   管理側が直接受け取った RunRecord だけを後半に渡す。ログ検証と出力解釈は Augur が行う。
4. 後半で subject、定義、世代、必須集合、全ノードの実行 ID、各テストの結果を照合する。
   skipped、空集合、欠落、二重、他の試行の証拠は通さない。
   結果が failed、cancelled、superseded、timed_out、quarantined なら先行作業を破棄する。

```sh
revisor-native plan-run --speculate "$pool" --ticket "$ticket" \
  --plan "$plan" --worktree "$checkout" --outcomes "$out"
node "$augur/bin/augur.mjs" tests seal --plan "$plan" --outcomes "$out" \
  --repo "$checkout" --json > "$seal"
revisor-native plan-run --speculate "$pool" --ticket "$ticket" \
  --plan "$plan" --worktree "$checkout" --outcomes "$out" --seal "$seal"
```

上記は個々の呼出しの形を示す。前半の終了コード 3 かつ `awaiting_seal` のときだけ
次へ進む。通常の plan-run の契約と違い、投機モードの終了コードは
0 が照合済みの試験成功、3 が未確定、2 が失敗・取消など、1 が入力・実行管理のエラー。
再送では新たに実行せず既存の状態を返す。受理済みの結果を再照合するには元の
実行 ID と同一内容の RunRecord が要る。エラー時は標準エラーも保存する。
作業用の進捗イベントを既存の審査チェーンの完了に変換してはならない。

## 管理情報

専用の pool ごとに次の limits.json を置く。各 digest は cloud-build と同じ正規化 JSON の
SHA-256 を使う。例の山括弧部分は実値が必要。

```json
{
  "schema": "revisor.plan-pool/1",
  "repository": "Example/Repo",
  "environmentDigest": "<immutable runner and toolchain digest>",
  "policyDigest": "<host policy digest>",
  "os": "linux", "arch": "x64", "profile": "ci",
  "maxParallel": 3, "cpu": 3, "ramMb": 384
}
```

チケットは `schema = revisor.plan-ticket/1`。
`repository`、`planDigest`、`subject`（prHeadSha、baseSha、treeHash）と
`requiredTestIds` を固定し、次を加える。

| 欄 | 意味 |
| --- | --- |
| reviewId / series | PR、統合系列。独立した系列は別々にする |
| generation | 管理側が正本の最新 head と base を読み戻して割り当てる正整数。通知順では決めない |
| poolDigest | limits.json の digest。環境版やポリシー変更時には世代も更新する |
| timeoutMs | キューと処理の期限。封印の受理にも期限がある。最長 24 時間 |
| dependsOn | 先行する候補の run の配列。空配列可。node の requires と別に扱う |
| retryOf | 同じ計画の再試行だけに指定。失敗した直前の run を指す。世代は上げ、初回を含め 3 回まで |

run はチケット全体の digest。重複した選択理由は selectedBy に全て残す。
一つのテストを複数ノードで実行する計画は受け入れない。
コントローラーが一つのワーカー領域で共有する queue.json に、ファイルロック下で
世代、実行枠、上流、状態、失敗したテスト ID と原因、実行 ID を保存する。
新しい世代は同じ系列の旧実行を失効させる。失敗した先行候補の子孫も取消対象となる。
`replan` と `cause` を受けた管理側は修正後の入力で Augur から再計画し、
新しい run を参照して後続を再投入する。旧結果の自動再利用や自動修正は行わない。

CPU、RAM、同時数と使用資源の和集合を計画ごとに一括予約し、内部の順序と排他は
既存のスケジューラに委ねる。未宣言または宣言変更時は専有・直列。単独でも上限を超えるもの、
測定できないゼロの要求量は保留とする。予約量は OS の実消費量ではなく、CI 側にも実行上限が要る。
同じ物理資源を使う別の pool を作らない。異なるホスト間のロックは提供しない。

通常停止は SIGTERM / SIGINT、または世代交代で伝える。起動済みの setup の cleanup と
プロセス終了を待つ。所有プロセスの強制終了時は PID の消滅だけで枠を再配分しない。
次の取引で回収不明の実行を隔離する。CI が子孫停止・作業領域と外部資源の後始末を
確認してから、証跡を保全し pool を退役させる。台帳は短命な専用ランナー向けで、自動圧縮はしない。

## 受入試験

Linux x64 の隔離領域で実行する。実測用ディレクトリは毎回新しくする。

```sh
ctest --test-dir native/build -R 'plan_scheduler|plan_executor|speculation' --output-on-failure
python3 native/tests/worker/measure_speculation.py native/build/revisor-native "$augur" "$new_dir" --rounds 3
```

後者は Augur の標準入口が利用できる場合だけ実行する。三つの時間のかかる合成テストを
同じ固定計画で直列、並列、投機の順を入れ替えて測る。候補作業の待ち、チェックの終了、
Augur の封印を分離して記録する。計測ログは外部送信しない。

公開可否は常に false。今回の入口は registered_checks、審査完了、マージ、リリースから独立する。
既存の必須試験、流出検査、承認、保護ルールを置き換えない。公開前には最新の対象について
正規の審査経路で全条件を再確認する。
