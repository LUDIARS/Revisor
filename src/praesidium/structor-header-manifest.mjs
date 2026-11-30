import { createHash } from "node:crypto";
import { closeSync, constants, fstatSync, lstatSync, openSync, opendirSync, readSync } from "node:fs";
import { join } from "node:path";
import { collectionError } from "./collection-errors.mjs";

export const structorPackageName = /^[a-z][a-z0-9-]{0,50}-[0-9a-f]{12}$/;
const commitHash = /^[0-9a-f]{40}$/;
const sha256 = /^[0-9a-f]{64}$/;
const projectCode = /^[a-z][a-z0-9-]{0,31}$/i;
const headerExtension = /\.(?:h|hh|hpp|hxx|inl|ipp)$/i;
const reservedDevice = /^(?:con|prn|aux|nul|conin\$|conout\$|(?:com|lpt)[0-9¹²³])$/i;
const FILE_LIMIT = 4096;
const ENTRY_LIMIT = FILE_LIMIT * 2;
const BYTE_LIMIT = 32 * 1024 * 1024;
const MANIFEST_LIMIT = 8 * 1024 * 1024;
const hash = bytes => createHash("sha256").update(bytes).digest("hex");
const record = value => value && typeof value === "object" && !Array.isArray(value);

function portablePath(path) {
  if (typeof path !== "string" || path.startsWith("-") || Buffer.byteLength(path) > 1024
      || /[\\:<>|"*?\x00-\x1f\x7f\ufffd\p{Cs}]/u.test(path)) return false;
  const parts = path.split("/");
  return parts.length <= 32 && parts.every(part => part && !part.startsWith(" ") && !/[. ]$/.test(part)
    && Buffer.byteLength(part) <= 255 && part.toLowerCase() !== ".git"
    && !reservedDevice.test(part.split(".", 1)[0].trim()));
}

export function parseHeaderManifest(raw, name) {
  const manifest = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(raw));
  if (!record(manifest) || manifest.schemaVersion !== 1 || !Array.isArray(manifest.files)
      || typeof manifest.project !== "string" || !projectCode.test(manifest.project) || typeof manifest.origin !== "string"
      || !portablePath(manifest.includeSubdir)
      || typeof manifest.treeSha256 !== "string" || !sha256.test(manifest.treeSha256)) {
    throw collectionError("structor.manifest-invalid");
  }
  if (manifest.name !== name || typeof manifest.commit !== "string" || !commitHash.test(manifest.commit)
      || name !== `${manifest.project.toLowerCase()}-${manifest.commit.slice(0, 12)}`) {
    throw collectionError("structor.name-commit-mismatch");
  }
  if (!manifest.files.length || manifest.files.length > FILE_LIMIT) throw collectionError("structor.limit");
  const files = new Map();
  let size = 0, previous;
  for (const entry of manifest.files) {
    if (!record(entry) || !portablePath(entry.path) || !headerExtension.test(entry.path)
        || typeof entry.sha256 !== "string" || !sha256.test(entry.sha256)
        || !Number.isSafeInteger(entry.size) || entry.size < 0) {
      throw collectionError("structor.manifest-invalid");
    }
    const pathBytes = Buffer.from(entry.path);
    if (previous && Buffer.compare(previous, pathBytes) >= 0) throw collectionError("structor.manifest-invalid");
    previous = pathBytes;
    if (entry.size > BYTE_LIMIT - size) throw collectionError("structor.limit");
    size += entry.size;
    files.set(entry.path, entry);
  }
  return { ...manifest, files };
}

export function requireHeaderDirectory(path) {
  const stat = lstatSync(path);
  if (!stat.isDirectory() || stat.isSymbolicLink()) throw collectionError("structor.unsafe-entry");
}

function readBoundedFile(path, limit, limitReason = "structor.limit") {
  const stat = lstatSync(path);
  if (!stat.isFile() || stat.isSymbolicLink()) throw collectionError("structor.unsafe-entry");
  if (stat.size > limit) throw collectionError(limitReason);
  const fd = openSync(path, constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0) | (constants.O_NONBLOCK ?? 0));
  try {
    // Check the identity after opening and bound reads even if a file grows.
    const opened = fstatSync(fd);
    if (!opened.isFile() || opened.dev !== stat.dev || opened.ino !== stat.ino || opened.size !== stat.size) {
      throw collectionError("structor.unsafe-entry");
    }
    const bytes = Buffer.alloc(stat.size + 1);
    let offset = 0;
    while (offset < bytes.length) {
      const count = readSync(fd, bytes, offset, bytes.length - offset, null);
      if (!count) break;
      offset += count;
    }
    if (offset !== stat.size) throw collectionError("structor.file-mismatch");
    return bytes.subarray(0, offset);
  } finally {
    closeSync(fd);
  }
}

export function readHeaderManifest(directory, name) {
  return parseHeaderManifest(readBoundedFile(join(directory, "manifest.json"), MANIFEST_LIMIT), name);
}

export function verifyHeaderTree(include, manifest) {
  const directories = [{ path: include, relative: "" }];
  const actual = new Map();
  let entries = 0;
  while (directories.length) {
    const directory = directories.pop();
    requireHeaderDirectory(directory.path);
    const handle = opendirSync(directory.path);
    try {
      for (let item; (item = handle.readSync()) !== null;) {
        if (++entries > ENTRY_LIMIT) throw collectionError("structor.limit");
        const relative = directory.relative ? `${directory.relative}/${item.name}` : item.name;
        if (!portablePath(relative) || (!item.isFile() && !item.isDirectory())) {
          throw collectionError("structor.unsafe-entry");
        }
        const path = join(directory.path, item.name);
        if (item.isDirectory()) {
          directories.push({ path, relative });
        } else {
          const expected = manifest.files.get(relative);
          if (!expected) throw collectionError("structor.file-list-mismatch");
          const bytes = readBoundedFile(path, expected.size, "structor.file-mismatch");
          const digest = hash(bytes);
          if (bytes.length !== expected.size || digest !== expected.sha256) throw collectionError("structor.file-mismatch");
          actual.set(relative, { digest, size: bytes.length });
        }
      }
    } finally {
      handle.closeSync();
    }
  }
  if (actual.size !== manifest.files.size) throw collectionError("structor.file-list-mismatch");
  const tree = createHash("sha256");
  for (const path of manifest.files.keys()) {
    const { digest, size } = actual.get(path);
    tree.update(`${path}\t${digest}\t${size}\n`, "utf8");
  }
  if (tree.digest("hex") !== manifest.treeSha256) throw collectionError("structor.tree-hash-mismatch");
}
