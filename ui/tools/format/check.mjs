// Domain: declarative-screen
// 宣言的UI の検査を、フォルダごとに行う。見つかった所を 1 行ずつ出し、直す所があれば 1 で終わる。
//   node check.mjs <宣言のフォルダ> [--own]
// 1 つずつの形は JSON Schema、宣言どうしと操作の一覧との食い違いは declaration.js で見る。
// --own はサービス自身の画面のための見方で、必須パーツが欠けていても落とす。付けなければ知らせるだけにする。
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

const here = (name) => readFileSync(new URL(name, import.meta.url), "utf8");
// declaration.js は画面の <script> に写す物で、export を持たない。写しに export を足して読む
const copy = mkdtempSync(join(tmpdir(), "declarative-ui-"));
writeFileSync(join(copy, "declaration.mjs"), `${here("declaration.js")}\nexport { checkDeclarations, text, value, holds };\n`);
export const { checkDeclarations, text, value, holds } = await import(pathToFileURL(join(copy, "declaration.mjs")).href).finally(() => rmSync(copy, { recursive: true, force: true }));
export const SCHEMA = JSON.parse(here("declarative-ui.schema.json"));

// この書式の JSON Schema が使う語だけの検査。npm の部品を入れないために持つ
const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const typeOf = (one) => (one === null ? "null" : Array.isArray(one) ? "array" : typeof one);
export function fits(rule, one, at = "") {
  const wrong = [], say = (what) => wrong.push(`${at || "全体"}: ${what}`);
  if (rule.$ref) wrong.push(...fits(SCHEMA.$defs[rule.$ref.split("/").pop()], one, at));
  const type = typeOf(one);
  if (rule.type && ![rule.type].flat().some((name) => name === type || (name === "integer" && Number.isInteger(one)))) return [`${at || "全体"}: ${[rule.type].flat().join(" か ")} にする`];
  if ("const" in rule && !same(rule.const, one)) say(`${JSON.stringify(rule.const)} にする`);
  if (rule.enum && !rule.enum.some((each) => same(each, one))) say(`${rule.enum.join("、")} のどれかにする`);
  if (type === "string" && ((rule.pattern && !new RegExp(rule.pattern, "u").test(one)) || one.length < (rule.minLength ?? 0))) say(`書き方が違う: ${one}`);
  if (type === "number" && one < (rule.minimum ?? -Infinity)) say(`${rule.minimum} 以上にする`);
  if (type === "array") { if (one.length < (rule.minItems ?? 0)) say(`${rule.minItems} 件以上にする`); if (rule.items) one.forEach((each, i) => wrong.push(...fits(rule.items, each, `${at}[${i}]`))); }
  if (type === "object") {
    for (const name of rule.required ?? []) if (!Object.hasOwn(one, name)) say(`${name} が無い`);
    for (const [name, each] of Object.entries(one)) {
      const inner = [...(rule.properties && Object.hasOwn(rule.properties, name) ? [rule.properties[name]] : []), ...Object.entries(rule.patternProperties ?? {}).filter(([pattern]) => new RegExp(pattern, "u").test(name)).map(([, next]) => next)];
      if (!inner.length && rule.additionalProperties === false) say(`知らない項目 ${name}`);
      else if (!inner.length && rule.additionalProperties) inner.push(rule.additionalProperties);
      for (const next of inner) wrong.push(...fits(next, each, `${at}.${name}`));
    }
  }
  for (const [word, good] of [["anyOf", (count) => count > 0], ["oneOf", (count) => count === 1]]) {
    if (!rule[word]) continue;
    const tried = rule[word].map((next) => fits(next, one, at));
    // 直す所がいちばん少ない候補だけを出す
    if (!good(tried.filter((found) => !found.length).length)) { const near = tried.filter((found) => found.length).sort((a, b) => a.length - b.length)[0]; wrong.push(...(near ?? [`${at || "全体"}: どれか 1 つだけにする`])); }
  }
  return wrong;
}
// kind と type で候補を 1 つに決めてから見る (anyOf の全部の候補の文句を出さない)
export const shape = (one) => (["app", "scene", "part", "operations"].includes(one?.kind) ? fits({ $ref: "#/$defs/" + one.kind }, one) : ["全体: kind は app scene part operations のどれか"]);

export function checkFolder(folder) {
  const wrong = [], missing = [], read = [];
  for (const file of readdirSync(folder).filter((name) => /\.(app|scene|part|operations)\.json$/.test(name)).sort()) {
    try {
      const text = readFileSync(join(folder, file), "utf8"), one = JSON.parse(text);
      if (text.charCodeAt(0) === 0xfeff) wrong.push(`${file}: BOM を付けない`);
      if (file !== `${one.name}.${one.kind}.json`) wrong.push(`${file}: ファイル名を ${one.name}.${one.kind}.json にする`);
      wrong.push(...shape(one).map((line) => `${file} ${line}`));
      read.push(one);
    } catch (error) { wrong.push(`${file}: JSON として読めない (${error.message})`); }
  }
  const apps = read.filter((one) => one.kind === "app"), rest = read.filter((one) => one.kind === "scene" || one.kind === "part");
  if (!apps.length) wrong.push("まとめ (*.app.json) が無い");
  if (!wrong.length) for (const app of apps) {
    const operations = read.find((one) => one.kind === "operations" && one.name === app.service);
    if (!operations) wrong.push(`${app.name}.app.json: 操作の一覧 ${app.service}.operations.json が無い`);
    const found = checkDeclarations([app, ...rest], operations);
    wrong.push(...found.wrong.map((line) => `${app.name}: ${line}`));
    missing.push(...found.missing.map((one) => ({ app: app.name, ...one })));
  }
  return { wrong: [...new Set(wrong)], missing };
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const folder = process.argv[2], own = process.argv.includes("--own");
  if (!folder || folder.startsWith("--")) { console.error("使い方: node check.mjs <宣言のフォルダ> [--own]"); process.exit(2); }
  const { wrong, missing } = checkFolder(folder);
  for (const line of wrong) console.log(`直す: ${line}`);
  for (const one of missing) console.log(`${own ? "直す" : "知らせ"}: ${one.app}: シーン ${one.scene} に、必須パーツ ${one.part} が無い。${one.why}`);
  if (!wrong.length && !missing.length) console.log("直す所はありません。");
  process.exitCode = wrong.length || (own && missing.length) ? 1 : 0;
}
