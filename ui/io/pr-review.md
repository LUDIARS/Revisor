# 審査の結果 (`pr-review`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-review`

受け取る値 (`#pr-review?名前=値`): `id`

必須パーツ:

- `pr-review`: 何が見つかり、何が止めているのかを読みます。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-head`、`pr-review`、`review-plan`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.advisories` | 文字の並び | 無い時がある |
| `pullRequest.anatomiaGate` | 組 (空あり) | 無い時がある |
| `pullRequest.anatomiaGate.message` | 文字 | 無い時がある |
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.geniusGuidance.cards` | 並び | 無い時がある |
| `pullRequest.geniusGuidance.cards[].judgment` | 文字 | 無い時がある |
| `pullRequest.geniusGuidance.cards[].rationale` | 文字 | 無い時がある |
| `pullRequest.geniusGuidance.cards[].situation` | 文字 | 無い時がある |
| `pullRequest.leakage` | 組 (空あり) | 無い時がある |
| `pullRequest.leakage.findings` | 並び | 無い時がある |
| `pullRequest.leakage.findings[].line` | 整数 (空あり) | 無い時がある |
| `pullRequest.leakage.findings[].path` | 文字 | 無い時がある |
| `pullRequest.leakage.findings[].rule` | 文字 | 無い時がある |
| `pullRequest.leakage.scannedAddedLines` | 整数 | 無い時がある |
| `pullRequest.leakage.totalFindings` | 整数 | 無い時がある |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.reasons` | 文字の並び | 無い時がある |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.reviewPlan` | 組 (空あり) | 無い時がある |
| `pullRequest.reviewPlan.advisor` | 文字 (空あり) | 無い時がある |
| `pullRequest.reviewPlan.advisorError` | 文字 (空あり) | 無い時がある |
| `pullRequest.reviewPlan.changeProfile.changedFiles` | 整数 | 無い時がある |
| `pullRequest.reviewPlan.changeProfile.changedLines` | 整数 | 無い時がある |
| `pullRequest.reviewPlan.changeProfile.kinds` | 文字の並び | 無い時がある |
| `pullRequest.reviewPlan.changeProfile.runtimeSurfaces` | 文字の並び | 無い時がある |
| `pullRequest.reviewPlan.review` | 組 | 無い時がある |
| `pullRequest.reviewPlan.review.label` | 文字 | 無い時がある |
| `pullRequest.reviewPlan.source` | `deterministic` `advised` | 無い時がある |
| `pullRequest.reviewPlan.stages[].id` | 文字 | 無い時がある |
| `pullRequest.reviewPlan.stages[].reason` | 文字 | 無い時がある |
| `pullRequest.reviewPlan.stages[].run` | 真偽 | 無い時がある |
| `pullRequest.reviewPlan.testSelection.skipped` | 並び | 無い時がある |
| `pullRequest.reviewPlan.testSelection.skipped[].name` | 文字 | 無い時がある |
| `pullRequest.reviewPlan.testSelection.skipped[].reason` | 文字 | 無い時がある |
| `pullRequest.reviewer` | 文字 (空あり) | 無い時がある |
| `pullRequest.security` | 組 (空あり) | 無い時がある |
| `pullRequest.security.findings` | 並び | 無い時がある |
| `pullRequest.security.findings[].file` | 文字 | 無い時がある |
| `pullRequest.security.findings[].line` | 整数 (空あり) | 無い時がある |
| `pullRequest.security.findings[].rule` | 文字 | 無い時がある |
| `pullRequest.security.findings[].severity` | 文字 | 無い時がある |
| `pullRequest.security.reason` | 文字 (空あり) | 無い時がある |
| `pullRequest.security.status` | `passed` `findings` `skipped` `error` | 無い時がある |
| `pullRequest.security.totalFindings` | 整数 | 無い時がある |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
