import { isAbsolute } from "node:path";

export default {
  post: ({ includes, verified }, names, host) => {
    if (includes.length !== names.length) return "every request needs an include directory";
    const expected = names.filter(name => !Object.hasOwn(host.includePackages ?? {}, name));
    if (verified.length !== expected.length) return "only Structor packages need verification evidence";
    if (!names.every((name, index) => Object.hasOwn(host.includePackages ?? {}, name)
      ? includes[index] === host.includePackages[name]
      : isAbsolute(includes[index]))) return "configured includes must take precedence";
    return verified.every(({ name, commit, verifiedAt }, index) => name === expected[index]
      && /^[0-9a-f]{40}$/.test(commit) && name.endsWith(`-${commit.slice(0, 12)}`)
      && Number.isFinite(Date.parse(verifiedAt))) || "missing or inconsistent Structor evidence";
  },
};
