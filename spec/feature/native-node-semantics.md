# C++ 版での Node の振る舞いの再現

## 目的

C++ 版 (`native/`) の判定と出力は Node 版と同じでなければならない。食い違いの多くは業務の規則では
なく、言語と実行環境の振る舞いの差から出る。その差を `native/src/common/` に閉じ、判定の側が
JavaScript や OS の規則を各自で書き直さないようにする。値の扱い・Unicode・正規表現の再現は
[`../plan/native-migration.md`](../plan/native-migration.md) の「突き合わせ」以下に書いてある。
ここにはそれ以外の、時刻・プロセス・数とバイト列を置く。

## SPEC-NATIVE-NODE-DATE: 時刻の文字列

- `Date.now()` と同じく、1970-01-01 からのミリ秒を整数で扱う。
- `toISOString()` と同じ形にする。0〜9999 年は 4 桁、それ以外は符号と 6 桁の年にする。
  負の値は切り捨てでなく床で日と時刻に分ける。
- `toUTCString()` と同じ形を HTTP の `Date` ヘッダに使う。
- OS の暦の関数は使わない。Windows と POSIX で引数も扱える範囲も違うため。

## SPEC-NATIVE-NODE-PROCESS: プロセスと OS の違い

- `process.platform`・`process.pid`・`process.execPath`・環境変数の書き換えと、
  `process.kill(pid, 0)` で見る生死の判定を 1 か所に置く。
- OS で中身が変わるものは `<名前>_win.cpp` と `<名前>_posix.cpp` に分け、CMake が選ぶ。
  ヘッダには OS の判定を書かない。呼ぶ側は両方の OS で同じ式が通るとき `is_windows()` で分ける。
- 見る権利の無いプロセスは「生きている」とみなす。消えたと決めつけて他人のロックを奪わないため。
- 対応していない OS ではビルドを止める。

## SPEC-NATIVE-NODE-NUMBERS: 数とバイト列の変換

- 文字列から整数を読むときは、読めなかったことと範囲を超えたことを値なしで返す。
  全体が整数のときだけ受ける読み方と、先頭の整数だけを読む読み方を分ける。
- 大きさを狭い整数型へ移すときは範囲を確かめ、入らなければ RangeError にする。
- `char` と `unsigned char` の読み替えはここの関数だけで行う。

## SPEC-NATIVE-NODE-VALUES: 審査ワーカーが値を読む共通の関数

- 無い値 (undefined) は空のポインタ、null は JSON の null で表し、読む関数はこの 2 つを混ぜない。
- undefined や null のプロパティを読んだときは、Node と同じ文面の TypeError を投げる。
- ファイル・子プロセス・JSON を読む関数は、読めなかったことを値なしで返し、扱いを呼ぶ側に任せる。
- 審査ワーカーの 2 つ以上のファイルが使うものだけを `native/src/worker/support` に置く。
  1 つのファイルだけが使うものは、そのファイルの中に置く。
