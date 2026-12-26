// Module hooks for http-parity.mjs: a test file that imports src/server.mjs or src/ui-server.mjs
// gets the recording wrapper instead (the wrapper and src/ itself get the real modules).
const wrapped = new Map([
  ["/src/server.mjs", "./server-wrapper.mjs"],
  ["/src/ui-server.mjs", "./ui-wrapper.mjs"],
]);

// Without `npm ci` (a local run), the workspace package the repository carries in its Lapilli
// submodule resolves to its source; nothing is installed.
const workspacePackages = new Map([
  ["@ludiars/one-shot", new URL("../../../../lib/lapilli/packages/one-shot/src/index.js", import.meta.url).href],
]);

async function resolveOrWorkspace(specifier, context, nextResolve) {
  try {
    return await nextResolve(specifier, context);
  } catch (error) {
    if (error?.code === "ERR_MODULE_NOT_FOUND" && workspacePackages.has(specifier)) {
      return { url: workspacePackages.get(specifier), format: "module", shortCircuit: true };
    }
    throw error;
  }
}

export async function resolve(specifier, context, nextResolve) {
  const resolved = await resolveOrWorkspace(specifier, context, nextResolve);
  const parent = context.parentURL ?? "";
  if (!parent.includes("/test/") && !parent.includes("/tests/parity/http/cases")) return resolved;
  const url = new URL(resolved.url);
  for (const [suffix, wrapper] of wrapped) {
    if (url.pathname.endsWith(suffix) && !url.search) {
      return { ...resolved, url: new URL(wrapper, import.meta.url).href, shortCircuit: true };
    }
  }
  return resolved;
}
