# PR の差分 (`pr-diff`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-diff`

受け取る値 (`#pr-diff?名前=値`): `id`、`path`

必須パーツ:

- `file-diff`: 変わった行を、前と後で見比べます。

## 読む

### `prs.diff`

変わったファイル 1 つの差分。段は `read`。使うパーツ: `file-diff`

今の口: `GET /api/local-prs/:id/diff`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |
| `path` | 文字 | 必須 | `{$props.path}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `diff` | 文字 | 必ず |

一覧に無い道は断る。長さの上限は無い。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr-files`
