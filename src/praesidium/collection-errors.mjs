/** @implements RV-PRAESIDIUM-05 — only collector-created failures carry public codes. */
const messages = new Map([
  ["source.nul", "non-text source"],
  ["source.invalid-utf8", "invalid UTF-8 source"],
  ["source.size-limit", "source size limit"],
  ["source.file-count-limit", "file count limit"],
  ["structor.location-unavailable", "Structor header package is unavailable"],
  ["structor.inside-reviewed-repo", "Structor header package is inside reviewed repository"],
  ["structor.unsafe-entry", "unsafe file or directory in Structor header package"],
  ["structor.manifest-invalid", "invalid Structor header manifest"],
  ["structor.name-commit-mismatch", "Structor package name does not match the manifest commit"],
  ["structor.registry-unavailable", "Structor repository registry is unavailable"],
  ["structor.repository-unregistered", "Structor project and origin do not match a registered LUDIARS repository"],
  ["structor.main-unavailable", "registered repository main or manifest commit is unavailable"],
  ["structor.commit-not-on-main", "Structor commit is not an ancestor of registered main"],
  ["structor.file-list-mismatch", "Structor header files do not match the manifest inventory"],
  ["structor.file-mismatch", "Structor header size or hash differs from the manifest"],
  ["structor.tree-hash-mismatch", "Structor header tree hash differs from the manifest"],
  ["structor.limit", "Structor header file count or size limit"],
]);
const codes = new WeakMap();

export function collectionError(code) {
  if (!messages.has(code)) throw new Error("unknown collection error code");
  const error = new Error(messages.get(code));
  codes.set(error, code);
  return error;
}

// Do not read exception messages/properties: arbitrary thrown objects may contain secrets or getters.
export function collectionErrorCode(error) {
  return codes.get(error);
}
