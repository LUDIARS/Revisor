import { contract } from '../contract-runtime.mjs'; /* augur-inject:import:23494bdb */
import augurContract_ce31e597 from '../../contracts/native-platform-probe.contract.mjs'; /* augur-inject:contract-predicate:9653a146 */
const PLATFORM_BY_NODE = new Map([
  ["win32", "windows"], ["linux", "linux"], ["darwin", "macos"], ["ios", "ios"], ["android", "android"],
]);
const PLATFORMS = new Set(PLATFORM_BY_NODE.values());

export function validateNativePlatforms(platforms) {
  if (platforms === undefined) return;
  if (!Array.isArray(platforms) || platforms.length === 0 || new Set(platforms).size !== platforms.length
      || [...platforms].some(platform => !PLATFORMS.has(platform))) throw new Error("invalid native unit");
}

export function requiresPlatformProbe(unit, nodePlatform = process.platform) {
  const platform = PLATFORM_BY_NODE.get(nodePlatform);
  return platform !== undefined && unit.platforms !== undefined && !unit.platforms.includes(platform);
}

export function platformProbeStatus(result) {
  if (result?.ok) return "passed";
  if (typeof result?.exitCode === "number" && result.exitCode !== 0) return "skipped";
  return "error";
}
// @ts-expect-error augur-inject
platformProbeStatus = contract(platformProbeStatus, { ...augurContract_ce31e597, contractId: 'C-30', mode: 'observe', sample: 1, where: 'src/praesidium/native-platforms.mjs:1', rule: 'contract-wrap', id: 'ce31e597' }); /* augur-inject:contract-wrap:ce31e597 */
