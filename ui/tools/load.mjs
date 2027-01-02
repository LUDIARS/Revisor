// Domain: monad-screens
// ui/ の中身を読む。操作は、今ある口 (interface/operations/) と、まだ口の無い物 (interface/planned/) を合わせて 1 つにする。
// どちらの書き方も同じで、今ある口には at (口を登録しているソース) を、まだ無い物には why (なぜ無いか) を書く。
import { existsSync, readFileSync, readdirSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { expand, expandInput } from "./shapes.mjs";

export const ROOT = fileURLToPath(new URL("..", import.meta.url));
const json = (path) => { try { return JSON.parse(readFileSync(path, "utf8")); } catch (error) { throw new Error(`${path}: ${error.message}`); } };
const files = (folder) => (existsSync(folder) ? readdirSync(folder).filter((name) => name.endsWith(".json")).sort().map((name) => [name, json(join(folder, name))]) : []);
const KEYS = ["level", "about", "input", "output", "errors", "route", "at", "find", "why", "note"];
const sources = new Map();
const source = (path) => { if (!sources.has(path)) sources.set(path, existsSync(path) ? readFileSync(path, "utf8") : null); return sources.get(path); };
// 道の中の、決まった文字の最後の区切り。「/api/projects/:id/specs」なら specs
const lastWord = (route) => route.split(" ").pop().split("?")[0].split("/").filter((one) => one && !/[:{*]/.test(one)).pop();

export function load(root = ROOT) {
  const wrong = [], service = json(join(root, "service.json"));
  for (const key of ["service", "code", "name", "backend", "contract"]) if (!service[key]) wrong.push(`service.json: ${key} が無い`);
  const declarations = files(join(root, "screens")).map(([, one]) => one), operations = {}, ready = {}, planned = {};
  for (const [folder, target] of [["operations", ready], ["planned", planned]]) for (const [file, group] of files(join(root, "interface", folder))) for (const [name, one] of Object.entries(group)) {
    const where = `${folder}/${file} ${name}`;
    if (operations[name]) { wrong.push(`${where}: 2 か所に書いてある`); continue; }
    for (const key of Object.keys(one)) if (!KEYS.includes(key)) wrong.push(`${where}: 知らない項目 ${key}`);
    for (const key of ["level", "about", "output", "route", folder === "planned" ? "why" : "at"]) if (!one[key]) wrong.push(`${where}: ${key} が無い`);
    if (folder === "operations" && one.at) {
      const text = source(join(root, "..", one.at)), word = one.find ?? lastWord(one.route ?? "");
      if (text === null) wrong.push(`${where}: ${one.at} が無い`); else if (word && !text.includes(word)) wrong.push(`${where}: ${one.at} に「${word}」が見つからない。口が移ったか、無くなっている`);
    }
    try {
      target[name] = operations[name] = { level: one.level, about: one.about, input: expandInput(one.input, "入力"), output: expand(one.output ?? {}, "答え"), errors: one.errors ?? [], route: one.route, note: one.note, ...(folder === "planned" ? { planned: { route: one.route, why: one.why } } : {}) };
    } catch (error) { wrong.push(`${where}: ${error.message}`); }
  }
  return { root, wrong, service, declarations, operations, ready, planned };
}

// レンダラと検査に渡す、操作の一覧の形。まだ口の無い物も、名前と入力は同じに見せる
export const forRenderer = ({ service, operations }, some = operations) => ({ format: "ludiars-ui/1", kind: "operations", name: service.service, contract: service.contract, operations: Object.fromEntries(Object.entries(some).sort(([a], [b]) => (a < b ? -1 : 1)).map(([name, { level, about, input }]) => [name, { level, about, input }])) });
