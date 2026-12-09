/**
 * Copies this package into a consuming repository as `lib/test-db` (the way Concordia
 * keeps its in-repo packages: `"@ludiars/test-db": "file:lib/test-db"`), and records
 * where it came from with a SHA-256 of every file. `--check` compares instead of copying
 * and exits 1 when the copy differs from this source (edit here, not in the copy).
 *
 *   node <Excubitor>/packages/test-db/vendor.mjs <consumer repo> [--check]
 */
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdir, readFile, readdir, rm, stat, writeFile } from 'node:fs/promises';
import { dirname, join, relative, sep } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { realpathSync } from 'node:fs';

export const SOURCE_DIR = dirname(fileURLToPath(import.meta.url));
export const TARGET_SUBDIR = join('lib', 'test-db');
export const MANIFEST = 'VENDORED.json';
const INCLUDED = ['package.json', 'README.md', 'vendor.mjs', 'src', 'templates'];

async function listFiles(root) {
  const files = [];
  const walk = async (path) => {
    for (const entry of await readdir(path, { withFileTypes: true })) {
      const full = join(path, entry.name);
      if (entry.isDirectory()) await walk(full);
      else if (!entry.name.endsWith('.test.ts') && !entry.name.endsWith('.test.js')) files.push(full);
    }
  };
  for (const name of INCLUDED) {
    const full = join(root, name);
    const info = await stat(full).catch(() => null);
    if (info?.isDirectory()) await walk(full);
    else if (info?.isFile()) files.push(full);
  }
  return files.map((file) => relative(root, file).split(sep).join('/')).sort();
}

const sha256 = (bytes) => createHash('sha256').update(bytes).digest('hex');

/** `{ path: sha256 }` of the package files under `root`. */
export async function fingerprint(root) {
  const result = {};
  for (const file of await listFiles(root)) result[file] = sha256(await readFile(join(root, file)));
  return result;
}

function sourceCommit() {
  try {
    return execFileSync('git', ['-C', SOURCE_DIR, 'rev-parse', 'HEAD'], { encoding: 'utf8' }).trim();
  } catch {
    return 'unknown';
  }
}

/** Copies the package into `<repo>/lib/test-db` and writes VENDORED.json. */
export async function vendorInto(repo, { source = SOURCE_DIR, commit = sourceCommit() } = {}) {
  const target = join(repo, TARGET_SUBDIR);
  const files = await fingerprint(source);
  await rm(target, { recursive: true, force: true });
  for (const file of Object.keys(files)) {
    await mkdir(dirname(join(target, file)), { recursive: true });
    await writeFile(join(target, file), await readFile(join(source, file)));
  }
  await writeFile(join(target, MANIFEST), `${JSON.stringify({ source: 'LUDIARS/Excubitor packages/test-db', commit, files }, null, 2)}\n`, 'utf8');
  return { target, files: Object.keys(files).length };
}

/** Lists files whose copy differs from the source (missing, extra or changed). */
export async function checkVendored(repo, { source = SOURCE_DIR } = {}) {
  const expected = await fingerprint(source);
  const actual = await fingerprint(join(repo, TARGET_SUBDIR));
  const names = new Set([...Object.keys(expected), ...Object.keys(actual)]);
  return [...names].filter((name) => expected[name] !== actual[name]).sort();
}

const invokedDirectly = () => {
  try {
    return import.meta.url === pathToFileURL(realpathSync(process.argv[1] ?? '')).href;
  } catch {
    return false;
  }
};

if (invokedDirectly()) {
  const [repo, flag] = process.argv.slice(2);
  if (!repo) {
    console.error('usage: node vendor.mjs <consumer repo> [--check]');
    process.exit(2);
  }
  const run = flag === '--check'
    ? checkVendored(repo).then((diff) => {
      if (diff.length === 0) return console.log('lib/test-db matches the source');
      console.error(`lib/test-db differs from the source: ${diff.join(', ')}`);
      process.exit(1);
    })
    : vendorInto(repo).then(({ target, files }) => console.log(`copied ${files} files to ${target}; add "@ludiars/test-db": "file:lib/test-db" to devDependencies`));
  run.catch((error) => {
    console.error(error instanceof Error ? error.message : String(error));
    process.exit(1);
  });
}
