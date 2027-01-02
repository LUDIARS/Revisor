// Domain: monad-screens
// 操作の入力と答えの形を、短い書き方から JSON Schema の形 (宣言的UI の shape) に広げ、本物の値と照らす。依存は無い。
//   文字   "text" "text:200" (200 文字まで) "integer" "number" "flag" "any"、時刻は "iso" (ISO 8601 の文字) "ms" (ミリ秒) "sec" (秒)
//   選ぶ物 "=open|closed"    空もある "text?"    並び ["text"]    名前が決まらない組 { "*": "integer" }
//   項目   { "id": "text", "link?": "text" }   名前の後ろの ? は、付かない時もある印
const BASE = {
  text: { type: "string" }, integer: { type: "integer" }, number: { type: "number" }, flag: { type: "boolean" }, any: {},
  iso: { type: "string", description: "ISO 8601 の時刻" }, ms: { type: "integer", description: "時刻 (ミリ秒)" }, sec: { type: "integer", description: "時刻 (秒)" },
};

export function expand(one, at = "") {
  if (typeof one === "string") {
    const empty = one.endsWith("?"), name = empty ? one.slice(0, -1) : one;
    const long = /^text:(\d+)$/.exec(name);
    const made = long ? { type: "string", maxLength: Number(long[1]) } : name.startsWith("=") ? { type: "string", enum: name.slice(1).split("|") } : BASE[name] && { ...BASE[name] };
    if (!made) throw new Error(`${at || "全体"}: 知らない型 ${one}`);
    if (!empty || !made.type) return made;
    return { ...made, type: [made.type, "null"], ...(made.enum ? { enum: [...made.enum, null] } : {}) };
  }
  if (Array.isArray(one)) {
    if (one.length !== 1 && !(one.length === 2 && one[1] === "?")) throw new Error(`${at}: 並びは [中身] か [中身, "?"]`);
    return { type: one[1] ? ["array", "null"] : "array", items: expand(one[0], `${at}[]`) };
  }
  if (one === null || typeof one !== "object") throw new Error(`${at || "全体"}: 型の書き方が違う`);
  const { "?": empty, ...fields } = one, type = empty ? ["object", "null"] : "object";
  if ("*" in fields) return { type, additionalProperties: true, each: expand(fields["*"], `${at}.*`) };
  const properties = {}, required = [];
  for (const [key, each] of Object.entries(fields)) {
    const maybe = key.endsWith("?"), name = maybe ? key.slice(0, -1) : key;
    properties[name] = expand(each, `${at}.${name}`);
    if (!maybe) required.push(name);
  }
  return { type, properties, ...(required.length ? { required } : {}) };
}

// 入力。知らない名前は受けない
export function expandInput(fields, at = "") {
  const made = expand(fields ?? {}, at);
  return { type: "object", additionalProperties: false, properties: made.properties, ...(made.required ? { required: made.required } : {}) };
}

const typeOf = (one) => (one === null ? "null" : Array.isArray(one) ? "array" : typeof one === "boolean" ? "boolean" : typeof one);
// 本物の値が形に合うか。形に書いていない項目は、知らせるだけにして more に入れる
export function compare(shape, one, at = "", more = new Set()) {
  const wrong = [], type = typeOf(one), wanted = [shape.type ?? []].flat();
  if (wanted.length && !wanted.some((name) => name === type || (name === "integer" && Number.isInteger(one)) || (name === "number" && type === "number"))) return { wrong: [`${at || "全体"}: ${wanted.join(" か ")} のはずが ${type}`], more };
  if (shape.enum && !shape.enum.includes(one)) wrong.push(`${at}: ${shape.enum.join("、")} に無い値 ${JSON.stringify(one)}`);
  if (type === "array" && shape.items) one.forEach((each, i) => wrong.push(...compare(shape.items, each, `${at}[${i}]`, more).wrong));
  if (type === "object") {
    for (const name of shape.required ?? []) if (!Object.hasOwn(one, name)) wrong.push(`${at}.${name}: 無い`);
    for (const [name, each] of Object.entries(one)) {
      const next = shape.properties?.[name] ?? shape.each;
      if (next) wrong.push(...compare(next, each, `${at}.${name}`, more).wrong);
      else if (shape.properties) more.add(`${at}.${name}`.replace(/\[\d+\]/g, "[]"));
    }
  }
  return { wrong, more };
}

// 人が読む型の言葉
export function typeText(shape) {
  if (!shape || (!shape.type && !shape.enum)) return "形の決まらない値";
  const types = [shape.type].flat(), empty = types.includes("null"), type = types.find((one) => one !== "null");
  const named = { string: "文字", integer: "整数", number: "数", boolean: "真偽", array: "並び", object: "組" }[type];
  const said = shape.enum ? shape.enum.filter((one) => one !== null).map((one) => `\`${one}\``).join(" ") : shape.description?.startsWith("時刻") || shape.description?.startsWith("ISO") ? shape.description : type === "array" && shape.items?.type && shape.items.type !== "object" ? `${typeText(shape.items)}の並び` : named;
  return said + (empty ? " (空あり)" : "");
}
