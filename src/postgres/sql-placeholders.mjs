// 呼ぶ側の SQL は SQLite と同じ `?` の位置パラメータで書く。 Postgres の driver へ渡す前に
// `$1, $2, ...` へ置き換える。 文字列のリテラル ('...')・引用した識別子 ("...")・
// コメント (-- と /* */)・ドル引用 ($tag$...$tag$) の中の `?` は置き換えない。
//
// Postgres の jsonb の演算子 `?` は Revisor の SQL では使わない (使うと位置パラメータと
// 見分けられない)。

const cache = new Map();
const CACHE_LIMIT = 512;

function skipQuoted(sql, start, quote) {
  for (let index = start + 1; index < sql.length; index += 1) {
    if (sql[index] !== quote) continue;
    // 引用符を 2 つ重ねたものは、引用の中の引用符そのもの。
    if (sql[index + 1] === quote) {
      index += 1;
      continue;
    }
    return index + 1;
  }
  return sql.length;
}

function skipLineComment(sql, start) {
  const end = sql.indexOf("\n", start);
  return end < 0 ? sql.length : end + 1;
}

function skipBlockComment(sql, start) {
  const end = sql.indexOf("*/", start + 2);
  return end < 0 ? sql.length : end + 2;
}

const DOLLAR_TAG = /^\$([A-Za-z_][A-Za-z0-9_]*)?\$/;

function skipDollarQuoted(sql, start) {
  const match = DOLLAR_TAG.exec(sql.slice(start));
  if (!match) return null;
  const tag = match[0];
  const end = sql.indexOf(tag, start + tag.length);
  return end < 0 ? sql.length : end + tag.length;
}

function translate(sql) {
  let output = "";
  let position = 0;
  let parameter = 0;
  while (position < sql.length) {
    const character = sql[position];
    let next = null;
    if (character === "'" || character === "\"") next = skipQuoted(sql, position, character);
    else if (character === "-" && sql[position + 1] === "-") next = skipLineComment(sql, position);
    else if (character === "/" && sql[position + 1] === "*") next = skipBlockComment(sql, position);
    else if (character === "$") next = skipDollarQuoted(sql, position);
    if (next !== null) {
      output += sql.slice(position, next);
      position = next;
      continue;
    }
    if (character === "?") {
      parameter += 1;
      output += `$${parameter}`;
    } else {
      output += character;
    }
    position += 1;
  }
  return output;
}

/** `?` の位置パラメータを `$n` にした SQL。 同じ SQL は覚えておく (文はほぼ固定)。 */
export function toPostgresPlaceholders(sql) {
  let translated = cache.get(sql);
  if (translated === undefined) {
    if (cache.size >= CACHE_LIMIT) cache.clear();
    translated = translate(sql);
    cache.set(sql, translated);
  }
  return translated;
}
