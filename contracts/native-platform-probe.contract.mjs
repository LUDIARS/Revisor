export default {
  post: (status, result) => {
    if (result?.ok) return status === "passed" || "successful preprocessing continues analysis";
    if (typeof result?.exitCode === "number" && result.exitCode !== 0) {
      return status === "skipped" || "a nonzero compiler exit is a coverage advisory";
    }
    return status === "error" || "an incomplete probe is a check error";
  },
};
