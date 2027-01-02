// Domain: monad-screens
// 今ある画面と、宣言のシーンの対応。today.json に手で書き、ソースが無くなった画面と、対応の無いシーンを見つける。
//   { "screens": [{ "title": "一覧", "route": "/items", "file": "web/src/Items.tsx", "scenes": ["items"], "note": "今と違う所" }, { "title": "ログイン", "route": "/login", "file": "…", "without": "作らない訳" }] }
import { existsSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { ROOT } from "./load.mjs";

export function today(loaded) {
  const wrong = [], path = join(ROOT, "today.json"), names = new Set(loaded.declarations.filter((one) => one.kind === "scene").map((one) => one.name)), shown = new Set();
  const rows = existsSync(path) ? JSON.parse(readFileSync(path, "utf8")).screens : [];
  if (!rows.length) wrong.push("today.json: 今ある画面が書いていない");
  for (const one of rows) {
    const where = `today.json ${one.route}`;
    for (const key of Object.keys(one)) if (!["title", "route", "file", "scenes", "without", "note"].includes(key)) wrong.push(`${where}: 知らない項目 ${key}`);
    if (!one.title || !one.route || !one.file) wrong.push(`${where}: title、route、file を書く`);
    if (Boolean(one.scenes?.length) === Boolean(one.without)) wrong.push(`${where}: scenes か without のどちらかを書く`);
    if (one.file && !existsSync(join(ROOT, "..", one.file))) wrong.push(`${where}: ${one.file} は、今は無い`);
    for (const scene of one.scenes ?? []) { if (!names.has(scene)) wrong.push(`${where}: シーン ${scene} が無い`); shown.add(scene); }
  }
  return { wrong, rows, fresh: [...names].filter((name) => !shown.has(name)).sort() };
}

export function todayMarkdown({ rows, fresh }, scenes, service) {
  const state = new Map(scenes.map((one) => { const all = [...one.reads, ...one.acts], none = all.filter((entry) => entry.planned); return [one.scene, !none.length ? "ある" : none.length === all.length ? "無い" : `一部 (無い物 ${none.length}/${all.length})`]; }));
  const cell = (one) => String(one).replaceAll("|", "\\|");
  const out = ["# 今ある画面との対応", "", "<!-- ui/today.json から node ui/tools/build.mjs が作る。手で直さない -->", "",
    `今ある画面の全部と、宣言のシーンの対応。「口」は、シーンが使う操作が ${service.name} (${service.backend}) にあるかどうか。今の画面は、まだこの宣言では動いていない。`, "",
    "| 今の画面 | 道 | シーン | 口 | 注 |", "|---|---|---|---|---|"];
  for (const one of rows) out.push(`| ${cell(one.title)} | \`${cell(one.route)}\` | ${one.scenes?.length ? one.scenes.map((name) => `[\`${name}\`](io/${name}.md)`).join(" ") : "作らない"} | ${[...new Set((one.scenes ?? []).map((name) => state.get(name)))].join("、")} | ${cell(one.without ?? one.note ?? "")} |`);
  out.push("");
  if (fresh.length) out.push("## 今ある画面に無いシーン", "", ...fresh.map((name) => `- [\`${name}\`](io/${name}.md)`), "");
  return out.join("\n");
}
