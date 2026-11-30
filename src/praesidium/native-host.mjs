/** Host-owned compiler/header locations; never read these paths from a reviewed repository. */
import { existsSync, readFileSync, realpathSync, statSync } from "node:fs";
import { dirname, isAbsolute, join, relative } from "node:path";
import { resolveConfigPath } from "../config.mjs";
import { collectionError } from "./collection-errors.mjs";
import { structorPackageName } from "./structor-header-manifest.mjs";
import { verifyStructorHeaders } from "./structor-headers.mjs";
import { contract } from '../contract-runtime.mjs'; /* augur-inject:import:09549ff6 */
import augurContract_430b8fef from '../../contracts/native-package-includes.contract.mjs'; /* augur-inject:contract-predicate:2c36131f */

const packageName = /^[a-z][a-z0-9-]{0,63}$/;
const record = value => value && typeof value === "object" && !Array.isArray(value);

function absoluteLocation(value, directory) {
  if (typeof value !== "string" || !isAbsolute(value) || /[\0-\x1f\x7f]/.test(value)) throw new Error("invalid host location");
  const resolved = realpathSync(value);
  const stat = statSync(resolved);
  if (directory ? !stat.isDirectory() : !stat.isFile()) throw new Error("invalid host location type");
  return resolved;
}

export function readNativeHost(root, env = process.env) {
  const path = join(dirname(resolveConfigPath(env)), "praesidium.host.json");
  if (!existsSync(path)) return { compilers: {}, includePackages: {} };
  // A PR must not become its own authority for external compiler/include paths.
  const rel = relative(realpathSync(root), realpathSync(path));
  if (!isAbsolute(rel) && rel !== ".." && !rel.startsWith("../") && !rel.startsWith("..\\")) throw new Error("host configuration is inside reviewed repository");
  if (statSync(path).size > 65536) throw new Error("host configuration size limit");
  const config = JSON.parse(readFileSync(path, "utf8"));
  if (!record(config) || config.version !== 1 || Object.keys(config).some(key => !["version", "compilers", "includePackages"].includes(key))) throw new Error("invalid native host configuration");
  const compilers = {}, includePackages = {};
  if (!record(config.compilers ?? {}) || !record(config.includePackages ?? {})) throw new Error("invalid native host locations");
  for (const [name, value] of Object.entries(config.compilers ?? {})) {
    if (!["c", "cpp"].includes(name)) throw new Error("unknown compiler kind");
    compilers[name] = absoluteLocation(value, false);
  }
  const packages = Object.entries(config.includePackages ?? {});
  if (packages.length > 64) throw new Error("header package limit");
  for (const [name, value] of packages) {
    if (!packageName.test(name)) throw new Error("invalid header package name");
    includePackages[name] = absoluteLocation(value, true);
  }
  return { compilers, includePackages };
}

function validatePackageNames(names) {
  if (!Array.isArray(names) || names.length > 32 || new Set(names).size !== names.length) throw new Error("invalid header packages");
  if (names.some(name => typeof name !== "string" || !packageName.test(name))) {
    throw new Error("header package not installed on inspection host");
  }
}

export function configuredPackageIncludes(names, host) {
  validatePackageNames(names);
  return names.map(name => {
    if (!Object.hasOwn(host.includePackages ?? {}, name)) throw new Error("header package not installed on inspection host");
    return host.includePackages[name];
  });
}

export async function nativePackageIncludes(names, host, options) {
  validatePackageNames(names);
  const includes = [], verified = [];
  for (const name of names) {
    if (Object.hasOwn(host.includePackages ?? {}, name)) {
      includes.push(host.includePackages[name]);
    } else {
      if (!structorPackageName.test(name)) throw new Error("header package not installed on inspection host");
      const { include, evidence } = await verifyStructorHeaders(name, options);
      includes.push(include);
      verified.push(evidence);
    }
  }
  return { includes, verified };
}
// @ts-expect-error augur-inject
nativePackageIncludes = contract(nativePackageIncludes, { ...augurContract_430b8fef, contractId: 'C-31', mode: 'observe', sample: 1, where: 'src/praesidium/native-host.mjs:59', rule: 'contract-wrap', id: '430b8fef' }); /* augur-inject:contract-wrap:430b8fef */

export async function prepareNativeHost(units, host, options, verified) {
  const includePackages = { ...host.includePackages };
  // Reuse verification only within this inspection. Validate before starting any compiler.
  for (const unit of new Set(units)) {
    const names = unit.packages ?? [];
    validatePackageNames(names);
    for (const name of names) {
      if (Object.hasOwn(includePackages, name)) continue;
      if (verified.length >= 32 && structorPackageName.test(name)) throw collectionError("structor.limit");
      const result = await nativePackageIncludes([name], host, options);
      includePackages[name] = result.includes[0];
      verified.push(...result.verified);
    }
  }
  return { ...host, includePackages };
}
