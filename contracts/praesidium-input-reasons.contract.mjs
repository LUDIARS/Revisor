const codes = new Set(["source.nul", "source.invalid-utf8", "source.size-limit", "source.file-count-limit"]);
for (const reason of [
  "location-unavailable", "inside-reviewed-repo", "unsafe-entry", "manifest-invalid",
  "name-commit-mismatch", "registry-unavailable", "repository-unregistered", "main-unavailable",
  "commit-not-on-main", "file-list-mismatch", "file-mismatch", "tree-hash-mismatch", "limit",
]) codes.add(`structor.${reason}`);

export default {
  post: (result) => {
    if (result.status !== "error" || !Object.hasOwn(result, "reason")) return true;
    return (result.reason === "inspection incomplete: check repository files, limits and praesidium.json"
      && result.findings.length === 0 && result.checks.length === 0
      && (!Object.hasOwn(result, "reasonCode") || codes.has(result.reasonCode))
      && Object.keys(result).every(key => ["tool", "version", "status", "findings", "checks", "reason", "reasonCode", "durationMs", "coverage"].includes(key))
      && validPackageCoverage(result.coverage))
      || "incomplete inspection must retain only the fixed reason, allowlisted code and verified package evidence";
  },
};

function validPackageCoverage(coverage) {
  if (coverage === undefined) return true;
  const packages = coverage?.nativeVerifiedPackages;
  return Array.isArray(packages) && packages.length > 0 && packages.length <= 32
    && Object.keys(coverage).length === 1
    && packages.every(({ name, commit, verifiedAt, ...other }) => /^[a-z][a-z0-9-]{0,50}-[0-9a-f]{12}$/.test(name)
      && /^[0-9a-f]{40}$/.test(commit) && name.endsWith(`-${commit.slice(0, 12)}`)
      && typeof verifiedAt === "string" && Number.isFinite(Date.parse(verifiedAt))
      && Object.keys(other).length === 0);
}
