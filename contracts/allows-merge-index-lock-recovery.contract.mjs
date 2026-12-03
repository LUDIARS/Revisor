export default {
  post: (allowed, [{ autoMerge, bypass, allowSystemFailureOverride, pullRequest, headSha }]) => {
    const sameHead = typeof pullRequest.reviewedHeadSha === "string"
      && headSha.toUpperCase() === pullRequest.reviewedHeadSha.toUpperCase();
    const expected = [
      autoMerge === true,
      !bypass,
      !allowSystemFailureOverride,
      pullRequest.status === "open",
      pullRequest.checkStatus === "test_ok",
      sameHead,
    ].every(Boolean);
    return allowed === expected || "lock recovery requires a normal auto-merge of the reviewed head";
  },
};
