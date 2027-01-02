// Domain: monad-screens
// ui/ の検査と、作る物の書き出し。見つかった所を 1 行ずつ出し、直す所があれば 1 で終わる。
//   node ui/tools/build.mjs           検査だけ。作る物が古ければ落とす
//   node ui/tools/build.mjs --write   interface/<サービス>.operations.json・planned.json と io/ を書き直す
//   node ui/tools/build.mjs --only <シーン,シーン>   そのシーンとパーツに関わる直す所だけを出す (作っている途中で使う)
// 見る物: 1 つずつの形、宣言どうし、必須パーツ (web/check.mjs)。操作に渡す型、答えに無い欄、言い換えの漏れ (io.mjs)。今ある画面の数え落とし (today.mjs)。
import { existsSync, mkdirSync, readFileSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { checkDeclarations, shape } from "./format/check.mjs";
import { indexMarkdown, inspect, markdown } from "./io.mjs";
import { forRenderer, load, ROOT } from "./load.mjs";
import { today, todayMarkdown } from "./today.mjs";

mkdirSync(join(ROOT, "io"), { recursive: true });
const write = process.argv.includes("--write"), only = process.argv.includes("--only") ? process.argv[process.argv.indexOf("--only") + 1].split(",") : null;
const loaded = load(), wrong = [];
for (const file of readdirSync(join(ROOT, "screens"))) {
  const text = readFileSync(join(ROOT, "screens", file), "utf8"), one = JSON.parse(text);
  if (!/\.(app|scene|part)\.json$/.test(file) || file !== `${one.name}.${one.kind}.json`) wrong.push(`${file}: ファイル名を <name>.<kind>.json にする`);
  if (text.charCodeAt(0) === 0xfeff || text.includes("\r")) wrong.push(`${file}: BOM と CR を付けない`);
  wrong.push(...shape(one).map((line) => `${file} ${line}`));
}
wrong.push(...shape(forRenderer(loaded, loaded.ready)), ...shape(forRenderer(loaded, loaded.planned)));
let io = { scenes: [] };
if (!wrong.length) {
  const found = checkDeclarations(loaded.declarations, forRenderer(loaded));
  wrong.push(...found.wrong, ...found.missing.map((one) => `シーン ${one.scene} に、必須パーツ ${one.part} が無い。${one.why}`));
  const placed = new Set();
  const visit = (one) => { if (one && typeof one === "object") { if (one.type === "part") placed.add(one.part); Object.values(one).forEach(visit); } };
  loaded.declarations.forEach(visit);
  for (const one of loaded.declarations) if (one.kind === "part" && !placed.has(one.name)) wrong.push(`part ${one.name}: どのシーンにも置いていない`);
  // パーツを置かない入口のシーン (hub-) には、必須パーツは要らない
  for (const one of loaded.declarations) if (one.kind === "scene" && !one.needs?.length && JSON.stringify(one.body).includes('"type":"part"')) wrong.push(`scene ${one.name}: 必須パーツ (needs) が無い`);
}
if (!wrong.length || only) { io = inspect(loaded); wrong.push(...io.wrong); }
// メニューから、リンクをたどって全部のシーンに着けるか。入口 (hub-) を使うサービスでは、「まだ動かない画面」の分け方が、今の口と合うか
if (io.scenes.length && !only) {
  const byName = new Map(io.scenes.map((one) => [one.scene, one])), reached = new Set(), walk = (name) => { if (reached.has(name) || !byName.has(name)) return; reached.add(name); byName.get(name).links.filter((link) => link.startsWith("#")).forEach((link) => walk(link.slice(1))); };
  io.scenes.filter((one) => one.menu).forEach((one) => walk(one.scene));
  for (const one of io.scenes) if (!reached.has(one.scene)) wrong.push(`scene ${one.scene}: メニューからたどり着けない`);
  const dead = (name) => { const all = [...byName.get(name)?.reads ?? [], ...byName.get(name)?.acts ?? []]; return all.length > 0 && all.every((entry) => entry.planned); };
  const links = (body, folded) => body.forEach((one) => { if (one.type === "link" && one.go && dead(one.go) !== folded) wrong.push(`シーンの入口: ${one.go} を「まだ動かない画面」${folded ? "から出す" : "に入れる"}`); if (one.body) links(one.body, folded || (one.type === "fold" && one.title === "まだ動かない画面")); });
  for (const one of loaded.declarations) if (one.kind === "scene" && one.name.startsWith("hub-")) links(one.body, false);
}
const now = today(loaded, io.scenes);
wrong.push(...now.wrong);

// 作る物
// 1 行に収まる物は 1 行で書く。直した所が、差分の 1 行で読める
const written = (one, pad = "") => {
  const flat = JSON.stringify(one);
  if (flat.length + pad.length <= 200 || typeof one !== "object" || one === null) return flat;
  const deep = pad + " ", lines = Array.isArray(one) ? one.map((each) => deep + written(each, deep)) : Object.entries(one).filter(([, each]) => each !== undefined).map(([key, each]) => `${deep}${JSON.stringify(key)}: ${written(each, deep)}`);
  return Array.isArray(one) ? `[\n${lines.join(",\n")}\n${pad}]` : `{\n${lines.join(",\n")}\n${pad}}`;
};
const made = new Map([[`interface/${loaded.service.service}.operations.json`, written(forRenderer(loaded, loaded.ready)) + "\n"], [`interface/${loaded.service.service}.planned.json`, written(forRenderer(loaded, loaded.planned)) + "\n"], ["今ある画面との対応.md", todayMarkdown(now, io.scenes, loaded.service)], ["io/README.md", indexMarkdown(io.scenes)]]);
for (const one of io.scenes) { made.set(`io/${one.scene}.json`, written(one) + "\n"); made.set(`io/${one.scene}.md`, markdown(one, loaded.service)); }
// どのシーンも使わない操作。custom の部品が直に呼ぶ口もあるので、知らせるだけにする
if (io.scenes.length && !only) { const used = new Set(io.scenes.flatMap((one) => [...one.reads, ...one.acts].map((entry) => entry.op))), idle = Object.keys(loaded.operations).filter((name) => !used.has(name)); if (idle.length) console.log(`知らせ: どのシーンも使わない操作 ${idle.join("、")}`); }
const mine = (line) => !only || only.some((name) => line.includes(name));
if (write && !only && wrong.length) console.log("直す所があるので、作る物は書き直していません。");
if (!only && !wrong.length) {
  for (const old of readdirSync(join(ROOT, "io"))) if (!made.has(`io/${old}`)) { if (write) rmSync(join(ROOT, "io", old)); else wrong.push(`io/${old}: 無いシーンの物。--write で書き直す`); }
  for (const [name, text] of made) {
    const path = join(ROOT, name);
    if (write) writeFileSync(path, text); else if (!existsSync(path) || readFileSync(path, "utf8").replaceAll("\r", "") !== text) wrong.push(`${name}: 古い。node ui/tools/build.mjs --write で書き直す`);
  }
}
const lines = [...new Set(wrong)].filter(mine);
for (const line of lines) console.log(`直す: ${line}`);
if (!lines.length) console.log(`直す所はありません。シーン ${io.scenes.length}、操作 ${new Set(io.scenes.flatMap((one) => [...one.reads, ...one.acts].map((entry) => entry.op))).size} (まだ口の無い物 ${Object.keys(loaded.planned).length})`);
process.exitCode = lines.length ? 1 : 0;
