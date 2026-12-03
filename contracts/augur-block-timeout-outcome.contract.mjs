export default {
  post: (outcome, domain, result, _durationMs, timeoutMs) => {
    if (result.timedOut !== true) return true;
    const minutes = new Intl.NumberFormat("ja-JP", { maximumSignificantDigits: 3 }).format(timeoutMs / 60_000);
    return outcome.status === "error" && outcome.runId === null
      && outcome.reason.includes(`動作ブロック (${domain})`)
      && outcome.reason.includes(`${minutes} 分`)
      || "an Augur timeout must report the configured duration as an error";
  },
};
