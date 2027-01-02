# Revisor の画面の宣言 (MONAD の画面)

Revisor が自分の画面を、コードではなく宣言で持つ所です。画面を**シーン**、使い回す部品を**パーツ**に分けて JSON で書きます。書式は AIFormat の [`FORMAT_SCREEN.md`](https://github.com/LUDIARS/AIFormat/blob/main/FORMAT_SCREEN.md) です。

**今動いている画面は、まだこの宣言を読んでいません。** 何がどこに当たるかは [今ある画面との対応](今ある画面との対応.md)、載せ替えに要る事は [載せ替えに要る事](載せ替えに要る事.md) にあります。

| 所 | 中身 | だれが書くか |
|---|---|---|
| `service.json` | サービスの名前、契約、相手のバックエンド | 手で書く |
| `interface/operations/*.json` | 画面が使う操作のうち、今ある口。段、入力、答え、断り、口の道とソース | 手で書く |
| `interface/planned/*.json` | 画面は要るが、まだ口の無い操作。口を作る人への仕様になる | 手で書く |
| `interface/revisor.operations.json`・`revisor.planned.json` | 上の 2 つを、レンダラと Praeforma が読む形にした物 | 作る物 |
| `screens/` | まとめ、シーン、パーツ | 手で書く |
| `io/<シーン>.md`・`.json` | シーンごとの IN/OUT。何を渡し、答えのどの欄を使い、どう断られるか | 作る物 |
| `today.json` → `今ある画面との対応.md` | 今ある画面とシーンの対応 | 左は手で書き、右は作る物 |
| `tools/` | 検査と書き出し。`tools/format/` は AIFormat の写しで、ここでは直さない | |

## 画面を足す・変える

1. 使う操作を `interface/operations/` に書く。口がまだ無ければ `interface/planned/` に書く。
2. `screens/` にパーツとシーンを書く。シーンには、必須パーツ (`needs`) を、何のために要るかと一緒に書く。
3. 書き直して、確かめる。npm の部品は要らない。

```sh
node ui/tools/build.mjs --write
node ui/tools/build.mjs
```

検査が落とす物: 書式に合わない宣言、無い操作、無い入力、足りない入力、受ける型に合わない値、答えに無い欄、言い換え表に無い値、欠けた必須パーツ、どこにも置いていないパーツ、メニューからたどり着けないシーン、ソースに見つからない口、古くなった作る物。

答えの形は、ソースを読んで書いた物です。本物の Revisor の答えと照らす試験は、まだありません。

## 操作の書き方

```json
{ "items.list": { "level": "read", "about": "品の一覧", "route": "GET /api/items", "at": "server/routes/items.ts",
  "input": { "q?": "text:200" }, "output": { "items": [{ "id": "text", "name": "text", "due_at?": "iso?" }] }, "errors": ["forbidden"] } }
```

- 型は `text` `text:200` `integer` `number` `flag` `iso` (ISO 8601) `ms` `sec` (時刻の整数) `any`。`=a|b` は決まった語。後ろの `?` は `null` の時がある印、名前の後ろの `?` は付かない時がある印。`[…]` は並び、`{ "*": "integer" }` は名前の決まらない組。
- 段は `read` (読むだけ)、`write` (取り返しがつく)、`human` (承認、鍵、削除、権限など、人が決める)。
- `at` のソースに、道の最後の言葉が無ければ検査が落ちる。道を組み立てている所では、`find` に探す言葉を書く。
