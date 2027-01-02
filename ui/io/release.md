# プロジェクト 1 つの公開 (`release`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#release`。Revisor 自身の画面でだけ開ける

受け取る値 (`#release?名前=値`): `project`

必須パーツ:

- `release-publish`: 新しい版を、説明を付けて公開します。
- `release-start`: まだ版の無いプロジェクトに、初めの版を付けます。

## 読む

### `releases.list`

プロジェクトごとの版と、GitHub へ送っていないマージ。段は `read`。使うパーツ: `release-publish`、`release-start`

今の口: `GET /api/releases`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `projects[].baseRef` | 文字 | 必ず |
| `projects[].githubReleaseAvailable` | 真偽 | 必ず |
| `projects[].nextMajor` | 文字 (空あり) | 無い時がある |
| `projects[].nextMinor` | 文字 (空あり) | 無い時がある |
| `projects[].repository` | 文字 | 必ず |
| `projects[].version.status` | `missing` `uninitialized` `invalid` `ready` | 必ず |
| `projects[].version.version` | 文字 (空あり) | 無い時がある |

断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `releases.initialize`

プロジェクトに初めの版を付ける。段は `human`。行う前に確かめる。使うパーツ: `release-start`

今の口: `POST /api/releases/:repository/initialize`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `version` | 文字 | 必須 | 入力欄「初めの版」 |
| `repository` | 文字 | 必須 | `{repository}` |
| `confirm` | 真偽 | 必須 | `true` |

答えの中身は使わない。行えたかどうかだけを見る。

土台の枝に、版を書いた変更を 1 つ足す。`confirm` は真でなければ断る。 断りは `error` に英語の文で返り、分けられる語が無い。

### `releases.publish`

今の土台を、新しい版として GitHub に公開する。段は `human`。行う前に確かめる。使うパーツ: `release-publish`

今の口: `POST /api/releases/:repository/publish`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `title` | 文字、256 文字まで | 必須 | 入力欄「公開の題」 |
| `notes` | 文字、60000 文字まで | 必須 | 入力欄「公開の説明」 |
| `githubRelease` | 真偽 | 必須 | 入力欄「GitHub に公開のページも作る」 |
| `repository` | 文字 | 必須 | `{repository}` |
| `kind` | `major` `minor` | 必須 | `minor`、`major` |
| `expectedVersion` | 文字 | 必須 | `{nextMinor}`、`{nextMajor}` |
| `confirm` | 真偽 | 必須 | `true` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `release.tag` | 文字 | 必ず |

`expectedVersion` が今の次の版と違うと断る。`confirm` は真でなければ断る。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#releases`
