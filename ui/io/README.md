# シーンごとの IN/OUT

<!-- node ui/tools/build.mjs が作る。手で直さない -->

シーンが、どの操作に何を渡し、答えのどの欄を使うか。宣言と操作の形から作る。同じ名前の `.json` は機械が読む物、`.md` は人が読む物で、中身は同じ。

| シーン | 題 | 読む | 行う | まだ口が無い物 |
|---|---|---|---|---|
| [`pr`](pr.md) | PR の判断と内容 | 2 | 4 |  |
| [`pr-analysis`](pr-analysis.md) | PR の作りの解析 | 1 | 0 |  |
| [`pr-diff`](pr-diff.md) | PR の差分 | 1 | 0 |  |
| [`pr-files`](pr-files.md) | PR で変わったファイル | 2 | 0 |  |
| [`pr-log`](pr-log.md) | PR の記録 | 1 | 0 |  |
| [`pr-new`](pr-new.md) | PR を出す | 1 | 1 |  |
| [`pr-review`](pr-review.md) | 審査の結果 | 1 | 0 |  |
| [`pr-tests`](pr-tests.md) | PR のテスト | 1 | 0 |  |
| [`project-new`](project-new.md) | プロジェクトを登録する | 1 | 2 | 2 |
| [`projects`](projects.md) | プロジェクト | 2 | 0 |  |
| [`prs`](prs.md) | PR の判断 | 2 | 0 |  |
| [`prs-done`](prs-done.md) | 終わった PR | 1 | 0 |  |
| [`quiz`](quiz.md) | クイズに答える | 2 | 2 | 3 |
| [`quizzes`](quizzes.md) | サービスの理解を確かめるクイズ | 1 | 1 |  |
| [`release`](release.md) | プロジェクト 1 つの公開 | 1 | 2 |  |
| [`releases`](releases.md) | 版の公開 | 1 | 0 |  |
| [`settings`](settings.md) | 設定 | 1 | 2 |  |
| [`settings-capacity`](settings-capacity.md) | 審査の数と費用の設定 | 1 | 1 |  |
| [`settings-hosts`](settings-hosts.md) | 開いてよいホスト名の設定 | 1 | 2 | 1 |
| [`settings-review`](settings-review.md) | 審査のしかたの設定 | 1 | 1 |  |
| [`settings-security`](settings-security.md) | 安全の確かめの設定 | 1 | 1 |  |
| [`test-flow`](test-flow.md) | テストの流れ | 1 | 0 |  |
| [`work`](work.md) | 審査の待ち行列 | 2 | 0 |  |
