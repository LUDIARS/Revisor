# 審査のしかたの設定 (`settings-review`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#settings-review`。Revisor 自身の画面でだけ開ける

必須パーツ:

- `set-review`: どの AI が、どう審査するかを決めます。

## 読む

### `settings.get`

審査の設定。段は `read`。使うパーツ: `set-review`

今の口: `GET /api/settings`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `settings.anatomiaFolder` | 文字 | 必ず |
| `settings.anatomiaReviewGateEnabled` | 真偽 | 必ず |
| `settings.augurFolder` | 文字 | 必ず |
| `settings.concordiaContextEnabled` | 真偽 | 必ず |
| `settings.fallbackReviewer` | `codex-sol` `claude-opus` | 必ず |
| `settings.forcedReviewEffort` | `` `low` `medium` `high` | 必ず |
| `settings.forcedReviewModel` | `` `opus` `sol` | 必ず |
| `settings.largeReviewLineThreshold` | 整数 | 必ず |
| `settings.multiDomainReviewThreshold` | 整数 | 必ず |
| `settings.oppositeModelReviewEnabled` | 真偽 | 必ず |
| `settings.planAdvisor` | `none` `augur` `reviewer` | 必ず |
| `settings.reviewScratchRoot` | 文字 | 必ず |
| `settings.securityFailOnSeverity` | `critical` `high` `medium` `low` | 必ず |
| `settings.securityMaxCostUsd` | 数 | 必ず |
| `settings.securityScanEnabled` | 真偽 | 必ず |
| `settings.workerCount` | 整数 | 必ず |

鍵は値を返さず、入っているかだけを返す。 断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `settings.save`

審査の設定を変える。段は `human`。行う前に確かめる。使うパーツ: `set-review`

今の口: `PUT /api/settings`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `anatomiaFolder` | 文字 | 必須 | 入力欄「作りの解析 (Anatomia) の場所」 |
| `reviewScratchRoot` | 文字 | 任意 | 入力欄「審査で使う作業場所」 |
| `fallbackReviewer` | `codex-sol` `claude-opus` | 必須 | 入力欄「会話の文脈が無い時に審査する AI」 |
| `oppositeModelReviewEnabled` | 真偽 | 任意 | 入力欄「作った AI とは別の AI に審査させる」 |
| `forcedReviewModel` | `` `opus` `sol` | 任意 | 入力欄「審査する AI を固定する」 |
| `forcedReviewEffort` | `` `low` `medium` `high` | 任意 | 入力欄「考える深さを固定する」 |
| `anatomiaReviewGateEnabled` | 真偽 | 任意 | 入力欄「作りの解析に通らない物は、審査の前に止める」 |
| `largeReviewLineThreshold` | 整数 | 任意 | 入力欄「調べる AI と決める AI を分ける、変わった行の数」 |
| `multiDomainReviewThreshold` | 整数 | 任意 | 入力欄「深く考えさせる、またがる領域の数」 |
| `planAdvisor` | `none` `augur` `reviewer` | 任意 | 入力欄「審査の決め方」 |
| `augurFolder` | 文字 | 任意 | 入力欄「Augur の場所」 |
| `concordiaContextEnabled` | 真偽 | 任意 | 入力欄「Concordia の会話を、審査の参考にする」 |
| `workerCount` | 整数 | 必須 | `{$reads.now.settings.workerCount}` |
| `securityScanEnabled` | 真偽 | 任意 | `{$reads.now.settings.securityScanEnabled}` |
| `securityFailOnSeverity` | `critical` `high` `medium` `low` | 任意 | `{$reads.now.settings.securityFailOnSeverity}` |
| `securityMaxCostUsd` | 数 | 任意 | `{$reads.now.settings.securityMaxCostUsd}` |

答えの中身は使わない。行えたかどうかだけを見る。

送らない項目は今のまま。ただし `concordiaContextEnabled` `securityScanEnabled` `securityFailOnSeverity` `securityMaxCostUsd` は、送らないと初めの値に戻る。だから宣言は、画面に出さない時もこの 4 つの今の値を一緒に送る。`anatomiaFolder` `fallbackReviewer` `workerCount` は必ず要る。鍵の項目も同じ口が受けるが、ここには書かない。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#settings`
