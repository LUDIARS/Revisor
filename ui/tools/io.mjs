// Domain: monad-screens
// シーンごとの IN/OUT を、宣言から割り出す。どの操作に何を渡し、答えのどの欄を見せるかを、置いたパーツの中までたどって集め、操作の形と食い違う所を出す。
//   const { wrong, scenes } = inspect(load());
import { typeText } from "./shapes.mjs";

const HOLE = /\{([^{}]+)\}/g, WHOLE = /^\{([^{}]+)\}$/;
const UNKNOWN = { shape: {} };
const typesOf = (shape) => [shape?.type ?? []].flat().filter((one) => one !== "null");
const TEXT = { shape: { type: "string" } };
const FIELD = { text: "string", textarea: "string", select: "string", datetime: "string", date: "string", number: "number", checks: "array", checkbox: "boolean" };
const PROP = { text: TEXT, number: { shape: { type: "number" } }, flag: { shape: { type: "boolean" } }, object: UNKNOWN, list: { shape: { type: "array", items: {} } } };

export function inspect(loaded) {
  const { operations, declarations } = loaded, wrong = [...loaded.wrong], scenes = [];
  const app = declarations.find((one) => one.kind === "app"), parts = new Map(declarations.filter((one) => one.kind === "part").map((one) => [one.name, one]));
  const say = (where, what) => { const line = `${where}: ${what}`; if (!wrong.includes(line)) wrong.push(line); };
  const saidErrors = app.words?.errors ?? {};

  for (const scene of declarations.filter((one) => one.kind === "scene")) {
    const reads = new Map(), acts = new Map(), placed = new Map(), links = [];
    // src は、答えのどこから来たか ({ entry, path })。entry.uses に、見せた欄を足していく
    const use = (value) => { if (value.src?.path) value.src.entry.uses.set(value.src.path, { shape: value.shape, required: value.required !== false && (value.src.entry.uses.get(value.src.path)?.required ?? true) }); return value; };
    const step = (value, name, where) => {
      const { shape } = value, types = typesOf(shape);
      const src = (more) => value.src && { entry: value.src.entry, path: value.src.path ? `${value.src.path}.${more}` : more };
      if (types[0] === "array") { if (/^\d+$/.test(name)) return itemOf(value); if (shape.items && Object.keys(shape.items).length) { say(where, `並びの中を ${name} で指している`); } return UNKNOWN; }
      if (types[0] === "object" && shape.each) return { shape: shape.each, src: src("*"), required: false };
      if (types[0] === "object" && shape.properties && !shape.properties[name]) { say(where, `${value.src ? `${value.src.entry.op} の答え` : "値"}に無い欄 ${value.src?.path ? value.src.path + "." : ""}${name}`); return UNKNOWN; }
      if (types.length && types[0] !== "object") { say(where, `${types[0]} の中を ${name} で指している`); return UNKNOWN; }
      if (!shape.properties) return { ...UNKNOWN, src: src(name) };
      return { shape: shape.properties[name], src: src(name), required: value.required !== false && Boolean(shape.required?.includes(name)) && ![shape.type].flat().includes("null") };
    };
    const itemOf = (value) => {
      if (typesOf(value.shape).length && typesOf(value.shape)[0] !== "array") return null;
      return { shape: value.shape.items ?? {}, src: value.src && { entry: value.src.entry, path: value.src.path + "[]" }, required: value.required };
    };
    const at = (path, here, where) => {
      const [head, ...rest] = path.split(".");
      if (!head.startsWith("$")) return path.split(".").reduce((value, name) => step(value, name, where), here.item ?? UNKNOWN);
      const first = head === "$item" ? here.item : head === "$up" ? here.up?.item : here[head];
      if (first === undefined) return UNKNOWN; // 使えない所は web/declaration.js が断る
      if (first.shape) return rest.reduce((value, name) => step(value, name, where), first);
      const [name, ...more] = rest;
      return more.reduce((value, each) => step(value, each, where), first[name] ?? UNKNOWN);
    };
    // 1 つの印。変換した後の型を返す
    const hole = (inner, here, where) => {
      const [paths, ...filters] = inner.split("|").map((one) => one.trim());
      const found = paths.split("??").map((path) => use(at(path.trim(), here, where)));
      let value = found[0];
      filters.forEach((filter, i) => {
        const [name, more] = filter.split(":"), types = typesOf(value.shape), time = value.shape.description ?? "";
        if (["datetime", "date", "time", "ago"].includes(name) && time === "時刻 (秒)" && filters[i - 1] !== "seconds") say(where, `秒の時刻 {${inner}} には、先に seconds をかける`);
        if (name === "seconds" && time !== "時刻 (秒)" && types.length) say(where, `{${inner}} は秒の時刻ではない`);
        if (["datetime", "date", "time", "ago"].includes(name) && types.length && !["string", "integer", "number"].includes(types[0])) say(where, `{${inner}} は時刻ではない`);
        if (["count", "join"].includes(name) && types.length && types[0] !== "array") say(where, `{${inner}} は並びではない`);
        if (name === "words" && !here.tone) for (const one of found) for (const each of one.shape.enum ?? []) if (each !== null && !(each in { ...here.words?.[more], ...app.words?.[more] })) say(where, `言い換え表 ${more} に ${each} が無い`);
        value = { shape: name === "num" || name === "seconds" || name === "count" ? { type: "number" } : name === "or" ? value.shape : { type: "string" }, src: undefined };
      });
      return filters.length ? { shape: value.shape } : value;
    };
    const see = (spec, here, where) => {
      if (typeof spec === "string") for (const [, inner] of spec.matchAll(HOLE)) { const value = hole(inner, here, where); if (!inner.includes("|") && ["object", "array"].includes(typesOf(value.shape)[0])) say(where, `{${inner}} は組か並びなので、そのままでは読めない文になる`); }
      else if (Array.isArray(spec)) spec.forEach((one) => { if (typeof one === "string") see(one, here, where); else { when(one.when, here, where); see(one.value, here, where); } });
    };
    // 値。全体が 1 つの印なら元の型のまま
    const valueOf = (spec, here, where) => {
      if (typeof spec === "string") { const whole = WHOLE.exec(spec); if (whole) return hole(whole[1], here, where); see(spec, here, where); return { shape: { type: "string" }, literal: HOLE.test(spec) ? undefined : spec }; }
      if (Array.isArray(spec)) { spec.forEach((one) => valueOf(one, here, where)); return { shape: { type: "array", items: {} } }; }
      if (spec !== null && typeof spec === "object") return { shape: { type: "object", properties: Object.fromEntries(Object.entries(spec).map(([name, one]) => [name, valueOf(one, here, where).shape])) } };
      return { shape: { type: spec === null ? "null" : typeof spec === "number" ? (Number.isInteger(spec) ? "integer" : "number") : "boolean" }, literal: spec };
    };
    const when = (one, here, where, picking = false) => {
      if (!one) return;
      if (Array.isArray(one)) return one.forEach((each) => when(each, here, where, picking));
      if (one.any) return when(one.any, here, where, picking);
      const value = use(at(one.path, here, where));
      for (const each of [one.is ?? one.not ?? one.in ?? one.notIn ?? one.has ?? []].flat()) {
        if (typeof each === "string" && /\{/.test(each)) see(each, here, where);
        else if (value.shape.enum && !("has" in one) && !value.shape.enum.includes(each)) say(where, `条件の ${one.path} は ${each} にならない`);
      }
    };

    // 操作に渡す値が、受ける型に合うか
    const LIKE = { integer: ["integer", "number"], number: ["integer", "number"], string: ["string"], boolean: ["boolean"], array: ["array"], object: ["object"], null: [] };
    const given = (where, op, name, value, source) => {
      const wanted = operations[op]?.input?.properties?.[name];
      if (!wanted) return;
      const want = [wanted.type ?? []].flat(), have = [value.shape.type ?? []].flat().filter((one) => one !== "null");
      if (value.literal === null) { if (!want.includes("null")) say(where, `${op} の ${name} は null を受けない`); return; }
      if (want.length && have.length && !have.some((one) => want.some((each) => LIKE[each].includes(one)))) say(where, `${op} の ${name} は ${want.join(" か ")} だが、${source} は ${have.join(" か ")}`);
    };
    const entryOf = (map, op, where) => {
      const key = op;
      if (!map.has(key)) map.set(key, { op, uses: new Map(), input: new Map(), empty: new Set(), parts: new Set(), calls: [] });
      if (!operations[op]) say(where, `操作の一覧に無い ${op}`); else if (!operations[op].output) say(where, `${op} の答えの形が、interface/answers か planned に無い`);
      return map.get(key);
    };
    const puts = (entry, name, source) => { if (!entry.input.has(name)) entry.input.set(name, new Set()); entry.input.get(name).add(source); };
    const show = (spec) => (typeof spec === "string" ? spec : JSON.stringify(spec));

    const act = (one, here, where, unit, fields = []) => {
      const entry = entryOf(acts, one.op, where), output = operations[one.op]?.output ?? {};
      entry.parts.add(unit.name);
      entry.confirm = entry.confirm || Boolean(one.confirm);
      for (const field of fields) {
        puts(entry, field.name, `入力欄「${typeof field.label === "string" ? field.label : field.name}」`);
        given(where, one.op, field.name, { shape: { type: FIELD[field.input] } }, `入力欄 ${field.name}`);
        if (field.blank === null) given(where, one.op, field.name, { shape: {}, literal: null }, "blank");
      }
      for (const [name, each] of Object.entries(one.input ?? {})) { puts(entry, name, show(each)); given(where, one.op, name, valueOf(each, here, where), show(each)); }
      see(one.label, here, where); see(one.confirm, here, where);
      const after = { ...here, $result: { shape: output, src: { entry, path: "" } } };
      see(one.done, after, where);
      if (one.show) body(one.show, after, `${where}.show`, unit);
      if (one.emit) valueOf(one.emit.with ?? {}, after, where);
      if (one.screen) see(one.screen, here, where);
    };
    const optionsFrom = (one, here, where) => {
      if (!one) return;
      for (const path of [one.from].flat()) {
        const list = use(at(path, here, where)), item = itemOf(list);
        if (!item) { say(where, `${path} は並びではない`); continue; }
        const mine = { ...here, up: here, item: typesOf(item.shape)[0] === "object" || !typesOf(item.shape).length ? item : { shape: { type: "object", properties: { value: item.shape }, required: ["value"] } } };
        see(one.value, mine, where); if (one.label) see(one.label, mine, where);
      }
    };
    const DO = {
      text: (one, here, where) => { see(one.value, here, where); see(one.tone, { ...here, tone: true }, where); },
      stat: (one, here, where) => { see(one.label, here, where); see(one.value, here, where); see(one.tone, { ...here, tone: true }, where); },
      section: (one, here, where, unit) => { see(one.title, here, where); body(one.body, here, where, unit); },
      grid: (one, here, where, unit) => body(one.body, here, where, unit), row: (one, here, where, unit) => body(one.body, here, where, unit),
      fold: (one, here, where, unit) => { see(one.title, here, where); body(one.body, here, where, unit); },
      detail: (one, here, where) => one.rows.forEach((row) => { when(row.when, here, where); see(row.label, here, where); see(row.value, here, where); }),
      list: (one, here, where, unit) => {
        for (const path of [one.from].flat()) {
          const list = at(path, here, where), item = itemOf(list);
          if (!item) { say(where, `${path} は並びではない`); continue; }
          if (one.empty && list.src) list.src.entry.empty.add(show(one.empty));
          const mine = { ...here, up: here, item };
          use(step(item, one.key.split(".")[0], where)); when(one.where, mine, where, true);
          (one.sort ?? []).forEach((each) => use(at(each.by, mine, where)));
          if (one.group) {
            see(one.group.by, mine, where);
            const shape = item.shape.properties ? { ...item.shape, properties: { ...item.shape.properties, group: {}, size: {} } } : item.shape;
            see(one.group.title, { ...mine, item: { ...item, shape } }, where);
          }
          if (one.title) see(one.title, mine, where);
          for (const each of [...(one.badges ?? []), ...(one.lines ?? [])]) if (typeof each === "string") see(each, mine, where); else { when(each.when, mine, where); see(each.value, mine, where); see(each.tone, { ...mine, tone: true }, where); }
          for (const each of one.columns ?? []) { see(each.label, here, where); see(each.value, mine, where); }
          if (one.body) body(one.body, mine, where, unit);
        }
        see(one.empty, here, where);
      },
      steps: (one, here, where) => { const item = itemOf(at(one.from, here, where)); if (!item) return say(where, `${one.from} は並びではない`); see(one.label, { ...here, up: here, item }, where); see(one.at, here, where); },
      filter: (one, here, where) => { see(one.label, here, where); optionsFrom(one.optionsFrom, here, where); if (one.emit) valueOf(one.emit.with ?? {}, here, where); },
      action: act,
      form: (one, here, where, unit) => {
        const $input = Object.fromEntries(one.fields.map((field) => [field.name, { shape: { type: FIELD[field.input] } }])), mine = { ...here, $input };
        one.fields.forEach((field) => { when(field.when, mine, where); valueOf(field.value ?? "", mine, where); see(field.label, mine, where); see(field.hint, mine, where); optionsFrom(field.optionsFrom, mine, where); });
        act(one.submit, mine, `${where}.submit`, unit, one.fields);
      },
      link: (one, here, where) => { see(one.label, here, where); if (one.to) see(one.to, here, where); if (one.screen) { see(one.screen, here, where); links.push(one.screen); } if (one.go) { valueOf(one.with ?? {}, here, where); links.push("#" + one.go); } if (one.emit) valueOf(one.emit.with ?? {}, here, where); },
      custom: (one, here, where) => { const spread = (value) => { if (value.src && !value.src.path.endsWith("[]")) use(value); }; for (const each of Object.values(one.with ?? {})) spread(valueOf(each, here, where)); },
      part: (one, here, where) => {
        const part = parts.get(app.swap?.[one.part] ?? one.part);
        if (!part) return; // 無いパーツは web/declaration.js が断る
        placed.set(part.name, part);
        for (const how of Object.values(one.on ?? {})) if (how.go) links.push("#" + how.go);
        // 置く側が渡した所では、まだ使ったことにしない。パーツの中で見せた欄だけを数える
        const $props = Object.fromEntries(Object.entries(part.props ?? {}).map(([name, prop]) => { const spec = one.with?.[name], whole = typeof spec === "string" && WHOLE.exec(spec); return [name, spec === undefined ? PROP[prop.type] : whole && !whole[1].includes("|") && !whole[1].includes("??") ? at(whole[1].trim(), here, where) : valueOf(spec, here, where)]; }));
        const mine = { $props, $state: Object.fromEntries(Object.keys(part.state ?? {}).map((name) => [name, TEXT])), words: part.words };
        const inside = `part ${part.name}`;
        Object.values(part.state ?? {}).forEach((first) => see(first, mine, inside));
        mine.$reads = Object.fromEntries(Object.entries(part.reads ?? {}).map(([key, read]) => {
          const entry = entryOf(reads, read.op, `${inside}.reads.${key}`);
          entry.parts.add(part.name);
          if (operations[read.op] && operations[read.op].level !== "read") say(inside, `${read.op} は読む操作ではない`);
          for (const [name, each] of Object.entries(read.input ?? {})) { puts(entry, name, show(each)); given(inside, read.op, name, valueOf(each, mine, inside), show(each)); }
          if (read.follow) puts(entry, read.follow.send, `前の答えの ${read.follow.next}`);
          const value = { shape: operations[read.op]?.output ?? {}, src: { entry, path: "" } };
          for (const name of ["continued", "more", "next"]) if (read.follow?.[name]) use(step(value, read.follow[name], inside));
          return [key, value];
        }));
        body(part.body, mine, inside, part);
      },
    };
    DO.table = DO.list;
    const body = (list, here, where, unit) => list.forEach((one, i) => { const place = `${where}/${i}`; when(one.when, here, place); DO[one.type]?.(one, here, place, unit); });
    body(scene.body, { $state: Object.fromEntries(Object.keys(scene.state ?? {}).map((name) => [name, TEXT])) }, `scene ${scene.name}`, scene);

    const tell = (entry, kind) => {
      const op = operations[entry.op];
      for (const code of op?.errors ?? []) if (!saidErrors[code]) say(`${entry.op}`, `断り ${code} の言い換えが、まとめの words.errors に無い`);
      const required = new Set(op?.input?.required ?? []);
      for (const name of required) if (!entry.input.has(name)) say(`scene ${scene.name}`, `${entry.op} の入力 ${name} を渡していない`);
      return {
        op: entry.op, level: op?.level, about: op?.about, ...(op?.route ? { route: op.route } : {}), ...(op?.planned ? { planned: op.planned } : {}),
        input: Object.fromEntries([...entry.input].map(([name, from]) => [name, { ...op?.input?.properties?.[name], required: required.has(name), from: [...from] }])),
        ...(kind === "act" ? { confirm: Boolean(entry.confirm) } : {}),
        output: Object.fromEntries([...entry.uses].sort(([a], [b]) => (a < b ? -1 : 1)).map(([path, { shape, required }]) => [path, { type: shape?.type ?? "any", ...(shape?.enum ? { enum: shape.enum } : {}), text: typeText(shape), required }])),
        ...(kind === "read" ? { empty: [...entry.empty] } : {}),
        errors: Object.fromEntries((op?.errors ?? []).map((code) => [code, saidErrors[code] ?? code])),
        ...(op?.note ? { note: op.note } : {}), parts: [...entry.parts].sort(),
      };
    };
    scenes.push({
      format: `${loaded.service.service}-ui-io/1`, scene: scene.name, title: scene.title, ...(scene.about ? { about: scene.about } : {}), address: `#${scene.name}`, menu: app.scenes.includes(scene.name), own: scene.own === true,
      state: scene.state ?? {}, needs: scene.needs ?? [], parts: [...placed.keys()].sort(),
      reads: [...reads.values()].map((one) => tell(one, "read")), acts: [...acts.values()].map((one) => tell(one, "act")), links: [...new Set(links)].sort(),
    });
  }
  return { wrong, scenes: scenes.sort((a, b) => (a.scene < b.scene ? -1 : 1)) };
}

// 人が読む形
const cell = (one) => String(one).replaceAll("|", "\\|").replaceAll("\n", " ");
const inputType = (one) => typeText(one) + (one.maxLength ? `、${one.maxLength} 文字まで` : "") + (one.maximum !== undefined ? `、${one.minimum ?? 0} から ${one.maximum}` : "");
export function markdown(one, service) {
  const out = [`# ${one.title} (\`${one.scene}\`)`, "", "<!-- node ui/tools/build.mjs が作る。手で直さない -->", ""];
  if (one.about) out.push(one.about, "");
  out.push(`開く所: \`${one.address}\`${one.menu ? "、メニューにある" : ""}${one.own ? `。${service.name} 自身の画面でだけ開ける` : ""}`, "");
  if (Object.keys(one.state).length) out.push("受け取る値 (`#" + one.scene + "?名前=値`): " + Object.entries(one.state).map(([name, first]) => `\`${name}\`${first ? ` (初めは ${first})` : ""}`).join("、"), "");
  out.push("必須パーツ:", "", ...one.needs.map((need) => `- \`${need.part}\`: ${need.why}`), "");
  const block = (entry, kind) => {
    out.push(`### \`${entry.op}\``, "", `${entry.about}${/[。)]$/.test(entry.about) ? "" : "。"}段は \`${entry.level}\`${kind === "act" && entry.confirm ? "。行う前に確かめる" : ""}。使うパーツ: ${entry.parts.map((name) => `\`${name}\``).join("、")}`, "");
    if (!entry.planned && entry.route) out.push(`今の口: \`${entry.route}\``, "");
    if (entry.planned) out.push(`**${service.name} (${service.backend}) に、まだ口が無い。** ${entry.planned.why} 想定する口: \`${entry.planned.route}\``, "");
    const given = Object.entries(entry.input), shown = Object.entries(entry.output);
    if (given.length) out.push("| 渡す物 | 型 | 必須 | 中身 |", "|---|---|---|---|", ...given.map(([name, each]) => `| \`${name}\` | ${cell(inputType(each))} | ${each.required ? "必須" : "任意"} | ${each.from.map((from) => (from.startsWith("入力欄") || from.startsWith("前の") ? cell(from) : `\`${cell(from)}\``)).join("、")} |`), "");
    else out.push("渡す物は無い。", "");
    if (shown.length) out.push("| 受け取って使う欄 | 型 | 必ずあるか |", "|---|---|---|", ...shown.map(([path, each]) => `| \`${path}\` | ${cell(each.text)} | ${each.required ? "必ず" : "無い時がある"} |`), "");
    else out.push("答えの中身は使わない。行えたかどうかだけを見る。", "");
    if (entry.empty?.length) out.push(`1 件も無い時: ${entry.empty.map((text) => `「${text}」`).join("、")}`, "");
    const errors = Object.entries(entry.errors);
    if (errors.length) out.push("断り:", "", ...errors.map(([code, text]) => `- \`${code}\`: ${text}`), "");
    if (entry.note) out.push(entry.note, "");
  };
  if (one.reads.length) { out.push("## 読む", ""); one.reads.forEach((entry) => block(entry, "read")); }
  if (one.acts.length) { out.push("## 行う", ""); one.acts.forEach((entry) => block(entry, "act")); }
  if (one.links.length) out.push("## 移る先", "", one.links.map((link) => `\`${link}\``).join("、"), "");
  return out.join("\n");
}
export function indexMarkdown(scenes) {
  const planned = (one) => [...one.reads, ...one.acts].filter((entry) => entry.planned).length;
  return ["# シーンごとの IN/OUT", "", "<!-- node ui/tools/build.mjs が作る。手で直さない -->", "",
    "シーンが、どの操作に何を渡し、答えのどの欄を使うか。宣言と操作の形から作る。同じ名前の `.json` は機械が読む物、`.md` は人が読む物で、中身は同じ。", "",
    "| シーン | 題 | 読む | 行う | まだ口が無い物 |", "|---|---|---|---|---|",
    ...scenes.map((one) => `| [\`${one.scene}\`](${one.scene}.md) | ${one.title} | ${one.reads.length} | ${one.acts.length} | ${planned(one) || ""} |`), ""].join("\n");
}
