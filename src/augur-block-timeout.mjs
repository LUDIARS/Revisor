export const DEFAULT_AUGUR_BLOCK_TIMEOUT_MS = 30 * 60_000;
const MAX_AUGUR_BLOCK_TIMEOUT_MS = 4 * 60 * 60_000;

export function validateAugurBlockTimeout(value = DEFAULT_AUGUR_BLOCK_TIMEOUT_MS) {
  if (!Number.isInteger(value) || value < 1 || value > MAX_AUGUR_BLOCK_TIMEOUT_MS) {
    throw new Error(`augur_block_timeout_ms must be an integer from 1 to ${MAX_AUGUR_BLOCK_TIMEOUT_MS}.`);
  }
  return value;
}
