// Excubitor site bootstrap setup entrypoint (spec/feature/service-bootstrap.md#SPEC-SERVICE-SITE-BOOTSTRAP).
// No arguments, non-interactive, idempotent. Prepares the checkout so `node src/cli.mjs serve` can start:
//   1. fetch the recorded lib/lapilli submodule commit
//   2. npm ci (dependencies from package-lock.json)
//   3. parse every module (same as `npm run check`)
// It never creates the Revisor config / master key, never registers repositories, never installs
// OS packages and never starts the service (Excubitor owns the start).

import { existsSync } from "node:fs";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { resolveManagedGitRoot } from "../../src/git-runtime.mjs";
import { runProcess } from "./lib/run-process.mjs";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");
const pathKey = Object.keys(process.env).find((key) => key.toUpperCase() === "PATH") ?? "PATH";
const env = {
  ...process.env,
  [pathKey]: [dirname(process.execPath), process.env[pathKey]].filter(Boolean).join(delimiter),
  CI: "true",
  GIT_TERMINAL_PROMPT: "0",
  npm_config_yes: "true",
};

function fail(message, code = 1) {
  console.error(`[revisor-site-setup] ${message}`);
  process.exit(code);
}

// Windows resolves git only from the Revisor-managed Git for Windows runtime
// (spec/feature/managed-git-runtime.md). Provisioning it needs an operator-supplied
// source, so setup only verifies it and fails closed when it is missing.
function gitCommand() {
  try {
    const managed = resolveManagedGitRoot({ env });
    return managed ? managed.git : "git";
  } catch (error) {
    return fail(error instanceof Error ? error.message : String(error));
  }
}

// Excubitor runs hooks without a shell and npm is a .cmd shim on Windows, so npm is
// started as `node npm-cli.js` from the npm bundled with the running Node.
function npmCli() {
  const nodeDir = dirname(process.execPath);
  const candidates = [
    join(nodeDir, "node_modules", "npm", "bin", "npm-cli.js"),
    join(nodeDir, "..", "lib", "node_modules", "npm", "bin", "npm-cli.js"),
  ];
  const found = candidates.find((candidate) => existsSync(candidate));
  return found ?? fail(`npm bundled with ${process.execPath} was not found`);
}

const steps = [
  ["submodule", gitCommand(), ["submodule", "update", "--init", "--", "lib/lapilli"]],
  ["npm ci", process.execPath, [npmCli(), "ci", "--no-audit", "--no-fund"]],
  ["syntax check", process.execPath, [join(root, "scripts", "check-syntax.mjs")]],
];

for (const [label, command, args] of steps) {
  let code;
  try {
    code = await runProcess(command, args, { cwd: root, env });
  } catch (error) {
    fail(`${label} could not start: ${error instanceof Error ? error.message : String(error)}`);
  }
  if (code !== 0) fail(`${label} failed (${code})`, code);
}
