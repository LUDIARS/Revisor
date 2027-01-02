# テストの流れ (`test-flow`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#test-flow`

必須パーツ:

- `test-flow`: 今、手で試せる物を選びます。

## 読む

### `prs.test-flow`

テストを待っている物と、通った物の一覧。段は `read`。使うパーツ: `test-flow`

今の口: `GET /api/test-workflow`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `products[].checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `products[].group` | 形の決まらない値 | 無い時がある |
| `products[].number` | 整数 | 必ず |
| `products[].pullRequestId` | 文字 | 必ず |
| `products[].qaMode` | `approved` `early` | 必ず |
| `products[].repository` | 文字 | 必ず |
| `products[].size` | 形の決まらない値 | 無い時がある |
| `products[].title` | 文字 | 必ず |
| `products[].updatedAt` | ISO 8601 の時刻 | 必ず |

1 件も無い時: 「テストを待っている物はありません。」

断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#prs`
