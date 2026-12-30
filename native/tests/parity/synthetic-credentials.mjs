// Deliberately invalid test material. Keep credential shapes in memory only.
// No random bytes, real keys, configuration reads or network access.
export function keyMarker(kind = "") {
  const type = kind ? `${kind} PRIVATE KEY` : "PRIVATE KEY";
  return `-----BEGIN ${type}-----`;
}

export function dummyPem(kind = "", body = "A".repeat(64)) {
  const begin = keyMarker(kind);
  return [begin, body, begin.replace("BEGIN", "END")].join("\n");
}

export function dummyWebhook(length) {
  return `https://discord.com/api/webhooks/123/${"x".repeat(length)}`;
}
