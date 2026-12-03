export default {
  post: (registration, body) => {
    const timeout = registration.augurBlockTimeoutMs;
    return Number.isInteger(timeout) && timeout >= 1 && timeout <= 14_400_000
      && timeout === (body.augur_block_timeout_ms ?? 1_800_000)
      || "registration must preserve the requested timeout or default to thirty minutes";
  },
};
