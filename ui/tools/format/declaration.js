// Domain: declarative-screen
// 宣言的UI (FORMAT_SCREEN.md、ludiars-ui/1) の値の読み方と、宣言の検査。画面は開かないので、ブラウザでもテストでも同じ物を使う。依存は無い。
//   const { wrong, missing } = checkDeclarations([まとめ, シーン…, パーツ…], 操作の一覧);
// wrong が空でなければ描かない。missing は、シーンに欠けている必須パーツ。描くのは止めない。
"use strict";

const UI_FORMAT = "ludiars-ui/1";
const MAX_READS = 12, MAX_NEST = 4;

// ---- 値 ----
// 道の頭。$ の付かない道は、いまの 1 件を指す
const ROOTS = ["$item", "$up", "$props", "$reads", "$state", "$input", "$result", "$event"];
const walk = (value, path) => path.split(".").reduce((at, name) => (at !== null && typeof at === "object" && Object.hasOwn(at, name) ? at[name] : undefined), value);
const blank = (value) => value === undefined || value === null || value === "" || (Array.isArray(value) && value.length === 0);
function at(path, scope) {
  const [head, ...rest] = path.split(".");
  if (!head.startsWith("$")) return walk(scope.item, path);
  if (head === "$item") return rest.length ? walk(scope.item, rest.join(".")) : scope.item;
  return rest.length ? walk(scope[head], rest.join(".")) : scope[head];
}
const clock = (options) => (value) => {
  const date = new Date(value);
  return Number.isNaN(date.getTime()) ? String(value) : new Intl.DateTimeFormat("ja-JP", options).format(date);
};
const DAY = { month: "numeric", day: "numeric" }, TIME = { hour: "numeric", minute: "2-digit" };
function span(ms) {
  const minutes = Math.max(0, Math.floor(ms / 60000));
  return minutes < 1 ? "1 分未満" : minutes < 60 ? `${minutes} 分` : minutes < 2880 ? `${Math.floor(minutes / 60)} 時間` : `${Math.floor(minutes / 1440)} 日`;
}
const FILTERS = {
  datetime: clock({ ...DAY, ...TIME }), date: clock({ ...DAY, weekday: "short" }), time: clock(TIME),
  ago: (value) => span(Date.now() - new Date(value).getTime()),
  seconds: (value) => Number(value) * 1000,
  num: (value) => (Number.isFinite(Number(value)) ? Number(value) : value),
  number: (value) => new Intl.NumberFormat("ja-JP").format(Number(value)),
  count: (value) => (Array.isArray(value) ? value.length : 0),
  join: (value, by = "、") => (Array.isArray(value) ? value.join(by) : String(value)),
  json: (value) => JSON.stringify(value, null, 2),
  truncate: (value, size = "40") => { const all = [...String(value)]; return all.length > Number(size) ? all.slice(0, Number(size)).join("") + "…" : String(value); },
  or: (value) => value,
  words: (value, table, scope) => scope.words[table]?.[value] ?? value,
};
// 空の値をそのまま渡す変換。ほかの変換は、空なら何もしない
const TAKES_BLANK = new Set(["or", "count", "words"]);
const HOLE = /\{([^{}]+)\}/g;
function hole(text, scope) {
  const [paths, ...filters] = text.split("|").map((part) => part.trim());
  let value;
  for (const path of paths.split("??")) {
    value = at(path.trim(), scope);
    if (!blank(value)) break;
  }
  for (const filter of filters) {
    const cut = filter.indexOf(":"), name = cut < 0 ? filter : filter.slice(0, cut), more = cut < 0 ? undefined : filter.slice(cut + 1);
    if (name === "or") { if (blank(value)) value = more ?? ""; continue; }
    if (blank(value) && !TAKES_BLANK.has(name)) continue;
    value = FILTERS[name](value, more, scope);
  }
  return value;
}
// 場合分け ([{ when, value }, …, "どれでもない時"]) を 1 つに決める
const choose = (spec, scope) => (Array.isArray(spec) ? choose(spec.find((one) => typeof one === "string" || holds(one.when, scope))?.value ?? spec.find((one) => typeof one === "string") ?? "", scope) : spec);
function text(spec, scope) {
  const found = choose(spec, scope);
  return String(found ?? "").replace(HOLE, (_, inside) => { const value = hole(inside, scope); return blank(value) ? "" : typeof value === "object" ? JSON.stringify(value) : String(value); });
}
// 全体が 1 つの {…} なら、数や配列のまま渡す
function value(spec, scope) {
  if (Array.isArray(spec)) return spec.map((one) => value(one, scope));
  if (spec !== null && typeof spec === "object") return Object.fromEntries(Object.entries(spec).map(([name, one]) => [name, value(one, scope)]));
  if (typeof spec !== "string") return spec;
  const whole = /^\{([^{}]+)\}$/.exec(spec);
  return whole ? hole(whole[1], scope) : text(spec, scope);
}
// 条件。配列は全部、any はどれか。picking (一覧の絞り込み) では、比べる相手が空なら絞らない
function holds(when, scope, picking = false) {
  if (when === undefined) return true;
  if (Array.isArray(when)) return when.every((one) => holds(one, scope, picking));
  if (when.any) return when.any.some((one) => holds(one, scope, picking));
  const found = at(when.path, scope);
  if ("empty" in when) return blank(found) === when.empty;
  const against = value(when.is ?? when.not ?? when.in ?? when.notIn ?? when.has, scope);
  if (picking && blank(against)) return true;
  if ("is" in when) return found === against || String(found ?? "") === String(against ?? "");
  if ("not" in when) return String(found ?? "") !== String(against ?? "");
  if ("in" in when) return against.includes(found);
  if ("notIn" in when) return !against.includes(found);
  return String(found ?? "").toLowerCase().includes(String(against).toLowerCase());
}

// ---- 検査 ----
const TEXT = "text", BODY = "body", WHEN = "when";
const ELEMENTS = {
  text: { value: TEXT, tone: "tone" },
  stat: { label: TEXT, value: TEXT, tone: "tone" },
  list: { from: "from", key: "plain", where: "where", sort: "sort", group: "group", limit: "number", empty: TEXT, title: "itemText", badges: "badges", lines: "lines", body: "itemBody" },
  table: { from: "from", key: "plain", where: "where", sort: "sort", limit: "number", empty: TEXT, columns: "columns" },
  detail: { rows: "rows" },
  steps: { from: "from", label: "itemText", at: TEXT },
  section: { title: TEXT, body: BODY },
  grid: { columns: "number", body: BODY },
  row: { body: BODY },
  fold: { title: TEXT, body: BODY },
  filter: { state: "state", label: TEXT, as: "as", options: "options", optionsFrom: "optionsFrom", all: TEXT, emit: "emit" },
  action: { label: TEXT, op: "op", input: "input", look: "look", confirm: TEXT, done: "resultText", show: "resultBody", screen: "screen", emit: "resultEmit" },
  form: { title: TEXT, fields: "fields", submit: "submit" },
  link: { label: TEXT, go: "go", with: "input", emit: "emit", screen: "screen", to: TEXT },
  part: { part: "name", with: "input", on: "on" },
  custom: { draw: "name", with: "input" },
};
const NEEDS = { text: ["value"], stat: ["label", "value"], list: ["from", "key", "title"], table: ["from", "key", "columns"], detail: ["rows"], steps: ["from", "label", "at"], section: ["body"], grid: ["columns", "body"], row: ["body"], fold: ["title", "body"], filter: ["state", "label"], action: ["label", "op"], form: ["fields", "submit"], link: ["label"], part: ["part"], custom: ["draw"] };
const IN_SCENE = ["part", "section", "grid", "row", "fold", "text", "link"];
const INPUTS = ["text", "textarea", "number", "select", "checks", "checkbox", "datetime", "date"];
const TONES = ["plain", "soft", "good", "warn", "bad", "accent"], LOOKS = ["plain", "main", "danger"];
const FIELD_KEYS = ["name", "label", "input", "required", "max", "value", "options", "optionsFrom", "hint", "when", "blank"];
const PROP_TYPES = { text: (one) => typeof one === "string", number: (one) => typeof one === "number", flag: (one) => typeof one === "boolean", object: (one) => one !== null && typeof one === "object" && !Array.isArray(one), list: Array.isArray };
const NAME = /^[a-z][a-z0-9-]*$/, WORD = /^[A-Za-z][A-Za-z0-9_]*$/;
const THEME = /^(bg|bg-surface|bg-surface-2|text|text-muted|border|accent|accent-hover|on-accent|green|orange|red|radius|radius-sm)$/;
const COLOR_OR_SIZE = /^(#[0-9a-fA-F]{3,8}|[0-9.]+(px|rem)|light-dark\(#[0-9a-fA-F]{3,8}, ?#[0-9a-fA-F]{3,8}\))$/;
const TOP = {
  app: ["service", "contract", "title", "scenes", "swap", "theme", "words"],
  scene: ["title", "about", "needs", "own", "state", "body"],
  part: ["title", "about", "own", "props", "emits", "reads", "state", "words", "body"],
};
const isHole = (one) => typeof one === "string" && /\{[^{}]+\}/.test(one);

// 宣言の並びを、種類と名前で引けるようにする
function sortDeclarations(list) {
  const out = { app: undefined, scene: new Map(), part: new Map() };
  for (const one of list) if (one?.kind === "app") out.app ??= one; else out[one?.kind]?.set?.(one.name, one);
  return out;
}
// シーンの中に置いてあるパーツの名前 (差し替える前の名前) の全部。ほかのパーツの中の物も数える
function placedParts(body, { app, part }, seen = new Set()) {
  const visit = (one) => {
    if (one === null || typeof one !== "object") return;
    if (Array.isArray(one)) return one.forEach(visit);
    if (one.type === "part" && !seen.has(one.part)) { seen.add(one.part); visit(part.get(app.swap?.[one.part] ?? one.part)?.body); }
    visit(one.body); visit(one.show); visit(one.submit);
  };
  visit(body);
  return seen;
}

// operations は kind が operations の宣言。渡さなければ、操作があるかと入力の名前は見ない
function checkDeclarations(list, operations) {
  // 形が大きく違う宣言 (並びの所に数があるなど) は、途中で読めなくなる。それも直す所として返す
  try { return checkAll(list, operations); } catch (error) { return { wrong: [`宣言: 読めない形 (${error.message})`], missing: [] }; }
}
function checkAll(list, operations) {
  const wrong = [], missing = [];
  const say = (where, what) => { const line = `${where}: ${what}`; if (!wrong.includes(line)) wrong.push(line); };
  const only = (where, thing, names) => { for (const name of Object.keys(thing)) if (!names.includes(name)) say(where, `知らない項目 ${name}`); };
  if (!Array.isArray(list)) return { wrong: ["宣言: 並びにする"], missing };
  const index = sortDeclarations(list), { app } = index;
  if (!app) return { wrong: ["宣言: まとめ (kind が app の物) が無い"], missing };
  const targetOf = (name) => index.part.get(app.swap?.[name] ?? name);

  // いま見ている宣言と、その場所で使える物。depth は list などの中に入った深さ
  let unit = {}, depth = 0, roots = new Set();
  const inside = (more, run) => { const was = [depth, roots]; depth += more.item ? 1 : 0; roots = new Set([...roots, ...(more.roots ?? [])]); try { run(); } finally { [depth, roots] = was; } };

  const plain = (where, one) => { if (typeof one !== "string" || !/^[A-Za-z0-9_-]+(\.[A-Za-z0-9_-]+)*$/.test(one)) say(where, `1 件の中の道にする: ${one}`); };
  const path = (where, one) => {
    if (typeof one !== "string" || !/^(\$?[A-Za-z0-9_-]+)(\.[A-Za-z0-9_-]+)*$/.test(one)) return say(where, `道の書き方が違う: ${one}`);
    const [head, name] = one.split(".");
    if (!head.startsWith("$") || head === "$item") { if (!depth) say(where, `いまの 1 件が無い所で ${one} を使っている`); return; }
    if (!ROOTS.includes(head)) return say(where, `知らない頭 ${head}`);
    if (head === "$up") { if (depth < 2) say(where, "入れ子の一覧でない所で $up を使っている"); return; }
    if (!name && head !== "$event" && head !== "$result" && head !== "$input") return say(where, `${head} の後に名前を書く`);
    if (head === "$reads" || head === "$props" || head === "$state") { const key = head.slice(1); if (!Object.hasOwn(unit[key] ?? {}, name)) say(where, `${key} に無い ${name}`); } else if (!roots.has(head)) say(where, `ここでは ${head} を使えない`);
  };
  const template = (where, one) => {
    if (typeof one !== "string") return;
    for (const [, inner] of one.matchAll(HOLE)) {
      const [paths, ...filters] = inner.split("|").map((part) => part.trim());
      for (const part of paths.split("??")) path(where, part.trim());
      for (const filter of filters) {
        const [name, more] = filter.split(":");
        if (!Object.hasOwn(FILTERS, name)) say(where, `知らない変換 ${name}`);
        else if (name === "words" && !Object.hasOwn(unit.words ?? {}, more)) say(where, `words に無い ${more}`);
      }
    }
    if (/[{}]/.test(one.replace(HOLE, ""))) say(where, "波かっこが閉じていない");
  };
  const texts = (where, one) => {
    if (typeof one === "string") return template(where, one);
    if (!Array.isArray(one)) return say(where, "文字か、場合分けの並びにする");
    one.forEach((each, i) => { if (typeof each === "string") return template(where, each); only(`${where}[${i}]`, each, ["when", "value"]); when(where, each.when); texts(where, each.value); });
  };
  const when = (where, one) => {
    if (one === undefined) return;
    if (Array.isArray(one)) return one.forEach((each) => when(where, each));
    if (one.any) { only(where, one, ["any"]); return one.any.forEach((each) => when(where, each)); }
    const how = ["is", "not", "in", "notIn", "has", "empty"].filter((name) => name in one);
    only(where, one, ["path", "is", "not", "in", "notIn", "has", "empty"]);
    if (typeof one.path !== "string") return say(where, "条件に path が無い");
    path(where, one.path);
    if (how.length !== 1) say(where, "条件の比べ方は 1 つだけ書く");
    for (const name of how) [one[name]].flat().forEach((each) => template(where, each));
  };
  const deep = (where, one) => { if (typeof one === "string") template(where, one); else if (one !== null && typeof one === "object") Object.entries(one).forEach(([name, each]) => deep(`${where}.${name}`, each)); };
  const from = (where, one) => [one].flat().forEach((each) => path(where, each));
  const tone = (where, one) => { if (TONES.includes(one)) return; if (isHole(one) || Array.isArray(one)) texts(where, one); else say(where, `知らない調子 ${one}`); };
  const names = (where, one, allowed, what) => { for (const name of Object.keys(one ?? {})) if (!allowed.includes(name)) say(where, `${what} ${name}`); };

  // ---- 操作 ----
  // given は { 入力の名前: 書いた値 }。値が印なら、中身は行う時まで分からない
  function input(where, op, given, sure = Object.keys(given)) {
    const shape = operations?.operations?.[op]?.input;
    if (!shape) return;
    for (const [name, one] of Object.entries(given)) {
      const field = shape.properties?.[name];
      if (!field) { say(where, `${op} の入力に無い ${name}`); continue; }
      if (one === undefined || isHole(one) || (one !== null && typeof one === "object")) continue;
      if (one === null && [field.type].flat().includes("null")) continue;
      if (field.enum && !field.enum.includes(one)) say(where, `${op} の ${name} に入れられない値 ${one}`);
    }
    for (const name of shape.required ?? []) if (!sure.includes(name)) say(where, `${op} の入力 ${name} が足りない`);
  }
  function act(where, one, given, sure) {
    if (!/^[a-z][a-z0-9-]*(\.[a-z0-9-]+)+$/.test(one.op ?? "")) return say(where, "操作名は「対象.動作」");
    if (!operations) return;
    const level = operations.operations?.[one.op]?.level;
    if (!level) return say(where, `操作の一覧に無い ${one.op}`);
    if (level === "read") return say(where, `${one.op} は読む操作。reads に書く`);
    if (level === "human" && !one.screen && !unit.own) say(where, `${one.op} は人だけの操作。サービスの画面の道 (screen) を書く`);
    input(where, one.op, given, sure);
  }

  // ---- 知らせと移り先 ----
  const emit = (where, one) => {
    if (unit.kind !== "part") return say(where, "emit はパーツの中だけで使う");
    only(where, one, ["event", "with"]);
    const fields = unit.emits?.[one.event];
    if (!fields) return say(where, `emits に無い知らせ ${one.event}`);
    names(where, one.with, fields, `知らせ ${one.event} に無い項目`);
    for (const name of fields) if (!Object.hasOwn(one.with ?? {}, name)) say(where, `知らせ ${one.event} の ${name} が足りない`);
    deep(where, one.with);
  };
  const go = (where, one, given) => {
    if (unit.kind !== "scene") return say(where, "go はシーンの中だけで使う。パーツは emit で知らせる");
    const scene = index.scene.get(one);
    if (!scene) return say(where, `無いシーン ${one}`);
    names(where, given, Object.keys(scene.state ?? {}), `シーン ${one} の state に無い`);
  };
  const on = (where, one, target) => {
    for (const [event, how] of Object.entries(one)) {
      const here = `${where}.${event}`;
      if (target && !Object.hasOwn(target.emits ?? {}, event)) say(here, `パーツ ${target.name} が出さない知らせ`);
      only(here, how, ["set", "go", "with", "emit"]);
      if (!how.set && !how.go && !how.emit) say(here, "set、go、emit のどれかを書く");
      inside({ roots: ["$event"] }, () => {
        names(here, how.set, Object.keys(unit.state ?? {}), "state に無い");
        deep(here, how.set); deep(here, how.with);
        if (how.go) go(here, how.go, how.with); else if (how.with) say(here, "with は go と一緒に書く");
        if (how.emit) emit(here, how.emit);
      });
    }
  };
  function place(where, one) {
    const target = targetOf(one.part), called = target && target.name !== one.part ? `${one.part} (差し替えた ${target.name})` : one.part;
    if (!target) return say(where, `無いパーツ ${app.swap?.[one.part] ?? one.part}`);
    if (target.own && !unit.own) say(where, `${called} は own の所にだけ置ける`);
    const props = target.props ?? {};
    names(where, one.with, Object.keys(props), `${called} が受けない値`);
    for (const [name, each] of Object.entries(props)) {
      const given = one.with?.[name];
      if (given === undefined) { if (!Object.hasOwn(each, "default")) say(where, `${called} に渡す ${name} が足りない`); continue; }
      if (!isHole(given) && PROP_TYPES[each.type] && !PROP_TYPES[each.type](given)) say(where, `${called} の ${name} は ${each.type}`);
    }
    if (one.on) on(`${where}.on`, one.on, target);
    if (depth && readsOf(target).length) say(where, `${called} は読む物を持つので、一覧の 1 件の中には置けない`);
  }
  // そのパーツと、中に置いたパーツが読む物。入力が渡す値で変わる物は、置いた所ごとに 1 件と数える
  function readsOf(part, at = part.name, trail = []) {
    if (trail.includes(part.name) || trail.length > MAX_NEST) return [];
    const out = Object.values(part.reads ?? {}).map((read) => { const made = JSON.stringify([read.op, read.input ?? {}, read.follow ?? null]); return made.includes("{$") ? at + made : made; });
    return [...out, ...readsIn(part.body, at, [...trail, part.name])];
  }
  function readsIn(body, at, trail) {
    const out = [];
    const visit = (one, here) => {
      if (one === null || typeof one !== "object") return;
      if (Array.isArray(one)) return one.forEach((each, i) => visit(each, `${here}/${i}`));
      if (one.type === "part") { const target = targetOf(one.part); if (target) out.push(...readsOf(target, here, trail)); }
      visit(one.body, here); visit(one.show, here); visit(one.submit, here);
    };
    visit(body, at);
    return out;
  }

  // ---- 要素 ----
  const item = (run) => inside({ item: true }, run), result = (run) => inside({ roots: ["$result"] }, run);
  const line = (where, each) => { if (typeof each === "string") return template(where, each); only(where, each, ["value", "tone", "when"]); texts(where, each.value); when(where, each.when); if (each.tone) tone(where, each.tone); };
  const options = (where, one) => one.forEach((each) => { if (typeof each.value !== "string" || typeof each.label !== "string") say(where, "選択肢は value と label の文字"); });
  const optionsFrom = (where, one) => { only(where, one, ["from", "value", "label"]); from(where, one.from); item(() => { template(where, one.value); if (one.label) template(where, one.label); }); };
  const CHECKS = {
    text: texts, plain, from, when, input: deep, tone, options, optionsFrom, emit, body,
    itemText: (where, one) => item(() => texts(where, one)), itemBody: (where, one) => item(() => body(where, one)), where: (where, one) => item(() => when(where, one)),
    resultText: (where, one) => result(() => texts(where, one)), resultBody: (where, one) => result(() => body(where, one)), resultEmit: (where, one) => result(() => emit(where, one)),
    number: (where, one) => { if (!Number.isInteger(one) || one < 1) say(where, "1 以上の整数にする"); },
    look: (where, one) => { if (!LOOKS.includes(one)) say(where, `知らない見せ方 ${one}`); },
    as: (where, one) => { if (!["buttons", "select", "text"].includes(one)) say(where, `知らない形 ${one}`); },
    state: (where, one) => { if (!Object.hasOwn(unit.state ?? {}, one)) say(where, `state に無い ${one}`); },
    screen: (where, one) => { template(where, one); if (!/^\/(?!\/)/.test(one)) say(where, "screen は / で始まる道"); },
    name: (where, one) => { if (!NAME.test(one)) say(where, "名前は小文字と数字と -"); },
    sort: (where, one) => one.forEach((each) => { only(where, each, ["by", "order", "down"]); plain(where, each.by); }),
    group: (where, one) => { only(where, one, ["by", "title", "order"]); item(() => { template(where, one.by); texts(where, one.title); }); },
    badges: (where, one) => item(() => one.forEach((each, i) => line(`${where}[${i}]`, each))), lines: (where, one) => item(() => one.forEach((each, i) => line(`${where}[${i}]`, each))),
    rows: (where, one) => one.forEach((each, i) => { only(`${where}[${i}]`, each, ["label", "value", "when"]); texts(where, each.label); texts(where, each.value); when(where, each.when); }),
    columns: (where, one) => one.forEach((each, i) => { only(`${where}[${i}]`, each, ["label", "value"]); texts(where, each.label); item(() => texts(where, each.value)); }),
    op() {}, go() {}, on() {}, fields() {}, submit() {}, // 下の element で、ほかの項目と合わせて見る
  };
  function form(where, one) {
    const seen = new Set(), given = {}, sure = Object.keys(one.submit?.input ?? {}), shape = operations?.operations?.[one.submit?.op]?.input;
    inside({ roots: ["$input"] }, () => {
      one.fields.forEach((each, i) => {
        const here = `${where}.fields[${i}]`, field = shape?.properties?.[each.name];
        only(here, each, FIELD_KEYS);
        if (!each.name || seen.has(each.name)) say(here, "name が無いか、重なっている");
        seen.add(each.name);
        given[each.name] = undefined;
        if (each.required || each.when || Object.hasOwn(each, "blank")) sure.push(each.name);
        if (!each.label) say(here, "label が無い");
        if (!INPUTS.includes(each.input)) say(here, `知らない入力 ${each.input}`);
        if (["select", "checks"].includes(each.input) && !each.options && !each.optionsFrom) say(here, "選択肢が無い");
        if (each.options) { options(here, each.options); for (const { value: one } of each.options) if (field?.enum && !field.enum.includes(one)) say(here, `${each.name} に入れられない選択肢 ${one}`); }
        if (each.optionsFrom) optionsFrom(here, each.optionsFrom);
        if (field?.maxLength && each.max > field.maxLength) say(here, `max が ${field.maxLength} を超えている`);
        when(here, each.when); deep(here, each.value); texts(here, each.label ?? ""); texts(here, each.hint ?? "");
      });
      element(`${where}.submit`, { type: "action", ...one.submit }, { ...given, ...one.submit?.input }, sure);
    });
  }
  function element(where, one, given = one?.input ?? {}, sure = undefined) {
    const keys = ELEMENTS[one?.type];
    if (!keys) return say(where, `知らない要素 ${one?.type}`);
    if (unit.kind === "scene" && !IN_SCENE.includes(one.type)) return say(where, `シーンには ${one.type} を直に置けない。パーツにする`);
    const lacks = NEEDS[one.type].filter((name) => one[name] === undefined);
    for (const name of lacks) say(where, `${one.type} に ${name} が無い`);
    for (const [name, each] of Object.entries(one)) {
      if (name === "type") continue;
      if (name === "when") when(`${where}.when`, each);
      else if (!keys[name]) say(where, `${one.type} に無い項目 ${name}`);
      else CHECKS[keys[name]](`${where}.${name}`, each);
    }
    if (lacks.length) return;
    if (one.type === "action") act(where, one, given, sure);
    if (one.type === "form") form(where, one);
    if (one.type === "part") place(where, one);
    if (one.type === "link") {
      if (["go", "emit", "screen", "to"].filter((name) => one[name]).length !== 1) say(where, "link は go、emit、screen、to のどれか 1 つ");
      if (one.go) go(where, one.go, one.with); else if (one.with) say(where, "with は go と一緒に書く");
    }
    if (one.type === "filter" && one.as !== "text" && !one.options && !one.optionsFrom) say(where, "選択肢が無い");
  }
  function body(where, one) {
    if (!Array.isArray(one)) return say(where, "要素の並びにする");
    one.forEach((each, i) => element(`${where}[${i}]`, each));
  }

  // ---- 宣言ごと ----
  const seen = new Set();
  for (const one of list) {
    const where = `${one?.kind} ${one?.name}`;
    if (one?.format !== UI_FORMAT) say(where, `format が ${UI_FORMAT} ではない`);
    if (!Object.hasOwn(TOP, one?.kind)) { say(where, "知らない kind"); continue; }
    if (!NAME.test(one.name ?? "") || seen.has(where)) say(where, "name は小文字と数字と - で、同じ種類の中で重ねない");
    seen.add(where);
    only(where, one, ["format", "kind", "name", ...TOP[one.kind]]);
    if (typeof one.title !== "string" || !one.title) say(where, "title が無い");
    for (const [name, first] of Object.entries(one.state ?? {})) if (!WORD.test(name) || typeof first !== "string") say(`${where}.state.${name}`, "名前は英数字と _、初めの値は文字にする");
  }
  for (const name of ["service", "contract"]) if (typeof app[name] !== "string" || !app[name]) say(`app ${app.name}`, `${name} が無い`);
  if (operations && (operations.name !== app.service || operations.contract !== app.contract)) say(`app ${app.name}`, `操作の一覧 (${operations.name}、${operations.contract}) と、service か contract が合わない`);
  if (list.filter((one) => one?.kind === "app").length > 1) say("宣言", "まとめは 1 つにする");
  if (!Array.isArray(app.scenes) || !app.scenes.length) say(`app ${app.name}.scenes`, "1 つ以上要る");
  for (const name of app.scenes ?? []) if (!index.scene.has(name)) say(`app ${app.name}.scenes`, `無いシーン ${name}`);
  for (const [name, each] of Object.entries(app.theme ?? {})) if (!THEME.test(name) || !COLOR_OR_SIZE.test(each)) say(`app ${app.name}.theme.${name}`, "名前か値が使えない");
  for (const name of Object.keys(app.words ?? {})) if (name !== "errors" && ![...index.part.values()].some((part) => Object.hasOwn(part.words ?? {}, name))) say(`app ${app.name}.words.${name}`, "どのパーツにも無い表");
  for (const name of Object.values(app.swap ?? {})) if (!index.part.has(name)) say(`app ${app.name}.swap`, `無いパーツ ${name}`);

  for (const one of index.part.values()) {
    const where = `part ${one.name}`;
    unit = one;
    for (const [name, each] of Object.entries(one.props ?? {})) {
      only(`${where}.props.${name}`, each, ["type", "default", "about"]);
      if (!WORD.test(name) || !Object.hasOwn(PROP_TYPES, each.type)) say(`${where}.props.${name}`, "名前は英数字と _、type は text number flag object list");
      else if (Object.hasOwn(each, "default") && !PROP_TYPES[each.type](each.default)) say(`${where}.props.${name}`, `default が ${each.type} ではない`);
    }
    for (const [name, first] of Object.entries(one.state ?? {})) {
      template(`${where}.state.${name}`, first);
      if ([...String(first).matchAll(HOLE)].some(([, inner]) => inner.split("|")[0].split("??").some((each) => !each.trim().startsWith("$props.")))) say(`${where}.state.${name}`, "初めの値に使える印は $props だけ");
    }
    for (const [name, each] of Object.entries(one.emits ?? {})) if (!WORD.test(name) || !Array.isArray(each) || each.some((field) => !WORD.test(field))) say(`${where}.emits.${name}`, "知らせの名前と、項目の名前の並びにする");
    for (const [key, read] of Object.entries(one.reads ?? {})) {
      const here = `${where}.reads.${key}`, follow = read.follow;
      if (!WORD.test(key)) say(here, "名前は英数字と _");
      only(here, read, ["op", "input", "follow"]);
      if (operations && operations.operations?.[read.op]?.level !== "read") say(here, `読む操作の一覧に無い ${read.op}`);
      if (follow) { only(`${here}.follow`, follow, ["items", "id", "send", "next", "continued", "more", "keep"]); for (const name of ["items", "id", "send", "next", "continued"]) if (!follow[name]) say(here, `follow に ${name} が無い`); }
      deep(here, read.input ?? {});
      input(here, read.op, { ...read.input, ...(follow?.send ? { [follow.send]: undefined } : {}) });
    }
    body(`${where}.body`, one.body);
  }
  // 入れ子の輪と深さは、置いた先までたどって見る
  const reach = (name, line) => { if (line.includes(name)) return say(`part ${line[0]}`, `パーツ ${name} が自分の中に入っている`); if (line.length >= MAX_NEST) return say(`part ${line[0]}`, `パーツの入れ子は ${MAX_NEST} 段まで`); const target = targetOf(name); if (target) for (const next of directParts(target.body)) reach(next, [...line, target.name]); };
  const directParts = (body) => { const out = []; const visit = (one) => { if (one === null || typeof one !== "object") return; if (Array.isArray(one)) return one.forEach(visit); if (one.type === "part") out.push(one.part); visit(one.body); visit(one.show); visit(one.submit); }; visit(body); return out; };
  for (const one of index.part.values()) for (const next of directParts(one.body)) reach(next, [one.name]);

  for (const one of index.scene.values()) {
    const where = `scene ${one.name}`;
    unit = one;
    body(`${where}.body`, one.body);
    const reads = new Set(readsIn(one.body, one.name, []));
    if (reads.size > MAX_READS) say(where, `読む物は 1 つのシーンで ${MAX_READS} 件まで (いま ${reads.size} 件)`);
    const placed = placedParts(one.body, index);
    for (const [i, need] of (one.needs ?? []).entries()) {
      only(`${where}.needs[${i}]`, need, ["part", "why"]);
      if (!NAME.test(need.part ?? "") || typeof need.why !== "string" || !need.why) say(`${where}.needs[${i}]`, "part と why を書く");
      else if (!placed.has(need.part)) missing.push({ scene: one.name, part: need.part, title: targetOf(need.part)?.title ?? need.part, why: need.why });
    }
  }
  return { wrong, missing };
}
