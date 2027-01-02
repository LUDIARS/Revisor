# 版の公開 (`releases`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#releases`、メニューにある

必須パーツ:

- `release-list`: どのプロジェクトを、次にどの版で公開できるかを見ます。
- `unsent-merges`: GitHub に出ていない変更が残っていないかを確かめます。

## 読む

### `releases.list`

プロジェクトごとの版と、GitHub へ送っていないマージ。段は `read`。使うパーツ: `release-list`、`unsent-merges`

今の口: `GET /api/releases`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pendingPublishes[].mergeCommitSha` | 文字 (空あり) | 無い時がある |
| `pendingPublishes[].mergedAt` | ISO 8601 の時刻 (空あり) | 無い時がある |
| `pendingPublishes[].number` | 整数 | 無い時がある |
| `pendingPublishes[].reason` | 文字 (空あり) | 無い時がある |
| `pendingPublishes[].repository` | 文字 | 必ず |
| `pendingPublishes[].title` | 文字 | 必ず |
| `projects[].nextMajor` | 文字 (空あり) | 無い時がある |
| `projects[].nextMinor` | 文字 (空あり) | 無い時がある |
| `projects[].repository` | 文字 | 必ず |
| `projects[].version.error` | 文字 (空あり) | 無い時がある |
| `projects[].version.status` | `missing` `uninitialized` `invalid` `ready` | 必ず |
| `projects[].version.version` | 文字 (空あり) | 無い時がある |

1 件も無い時: 「登録したプロジェクトはありません。」、「送っていないマージはありません。」

断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#release`
