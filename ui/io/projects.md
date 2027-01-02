# プロジェクト (`projects`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#projects`、メニューにある

必須パーツ:

- `project-list`: 登録してあるプロジェクトの版とテスト、整理の勧めを見ます。

## 読む

### `projects.list`

登録したプロジェクトの一覧。段は `read`。使うパーツ: `project-list`

今の口: `GET /api/repositories`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `repositories[].baseRef` | 文字 | 必ず |
| `repositories[].refactoringProposal` | 組 (空あり) | 無い時がある |
| `repositories[].refactoringProposal.advisory` | 文字 (空あり) | 無い時がある |
| `repositories[].refactoringProposal.status` | `suggested` `clear` `unmeasured` | 無い時がある |
| `repositories[].repository` | 文字 | 必ず |
| `repositories[].rootPath` | 文字 | 必ず |
| `repositories[].testCases` | 並び | 必ず |
| `repositories[].testCases[].always` | 真偽 | 必ず |
| `repositories[].testCases[].args` | 文字の並び | 必ず |
| `repositories[].testCases[].command` | 文字 | 必ず |
| `repositories[].testCases[].name` | 文字 | 必ず |
| `repositories[].testCases[].runtime` | 真偽 | 必ず |

1 件も無い時: 「登録したプロジェクトはありません。」

断りは `error` に英語の文で返り、分けられる語が無い。

### `releases.list`

プロジェクトごとの版と、GitHub へ送っていないマージ。段は `read`。使うパーツ: `project-list`

今の口: `GET /api/releases`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `projects[].repository` | 文字 | 必ず |
| `projects[].version.version` | 文字 (空あり) | 無い時がある |

断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#project-new`、`#prs`
