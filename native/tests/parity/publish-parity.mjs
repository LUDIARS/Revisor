#!/usr/bin/env node
// Stage 5e parity for publication: release versions and notes, .revisor-version, release tags and
// the private prepared-merge ref, the checked push to GitHub, the GitHub Workflow push, the
// prepared-merge decision, publishMergedPullRequest and squashMergeLocalPullRequest. One fixture
// (fixed commit dates, so both sides get the same SHAs) is copied twice; the same calls go to the
// Node modules (one copy) and to `revisor-native merge` (the other), and values, errors and the Git
// state they leave are compared. Each side's root path compares as <root>.
//
// "GitHub" is a bare repository in the fixture. Calls that take a remote git get one that swaps the
// GitHub URL for it; publishMergedPullRequest and the squash merge use the real authenticated git,
// whose environment points HOME at a gitconfig that rewrites the GitHub URL to that repository.
//
//   node native/tests/parity/publish-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { cpSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-publish-parity-"));
Object.assign(process.env, {
  HOME: join(work, "home"),
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
});
mkdirSync(process.env.HOME, { recursive: true });

const releaseVersion = await load("src/release-version.mjs");
const releaseNotes = await load("src/release-notes.mjs");
const versionRoot = await load("src/version-root.mjs");
const localVersion = await load("src/local-version.mjs");
const gitPublication = await load("src/git-publication.mjs");
const plainPublication = await load("src/plain-git-publication.mjs");
const preparedMerge = await load("src/prepared-merge.mjs");
const releasePreparation = await load("src/release-preparation.mjs");
const deferredPublication = await load("src/deferred-publication.mjs");
const workflowPublication = await load("src/github-workflow-publication.mjs");
const releasePublisher = await load("src/release-publisher.mjs");
const localMerge = await load("src/local-merge.mjs");
const publishPending = await load("src/publish-pending.mjs");
const releaseChannel = await load("src/manual-release-channel.mjs");
const packageVersion = await load("src/package-version.mjs");
const repositoryChanges = await load("src/repository-changes.mjs");
const manualRelease = await load("src/manual-release.mjs");
const releaseService = await load("src/release-service.mjs");
const { PublicationCoordinator } = await load("src/publication-coordinator.mjs");
const baseReconcile = await load("src/base-reconcile.mjs");
const config = await load("src/config.mjs");
const workspace = await load("src/workspace.mjs");
const { BaseMovedError, RevisorError } = await load("src/errors.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

function sh(cwd, ...gitArgs) {
  const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
  if (result.status !== 0) throw new Error(`fixture git ${gitArgs.join(" ")}: ${result.stderr}`);
  return result.stdout.trim();
}
function write(path, text) {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, text);
}
function commit(cwd, message, files) {
  for (const [path, text] of Object.entries(files)) write(join(cwd, path), text);
  sh(cwd, "add", "--all");
  sh(cwd, "commit", "-q", "-m", message);
  return sh(cwd, "rev-parse", "HEAD");
}

// The fixture: repo (the registered checkout), merge (Revisor's merge repository, a clone of it)
// and github.git (the "GitHub" remote) with ghwork (a clone that pushes to it).
const fixture = join(work, "fixture");
const repo = join(fixture, "repo");
mkdirSync(repo, { recursive: true });
sh(repo, "init", "-q", "-b", "main");
commit(repo, "initial", { "README.md": "# Example\n" });
for (const [branch, message, files] of [
  ["feature/one", "feat: one", { "src/one.js": "export const one = 1;\n" }],
  ["feature/two", "feat: two", { "src/two.js": "export const two = 2;\n" }],
  ["feature/three", "feat: three", { "src/three.js": "export const three = 3;\n" }],
  ["feature/four", "feat: four", { "src/four.js": "export const four = 4;\n" }],
  ["feature/version", "chore: version", { ".revisor-version": "9.9.9\n" }],
  ["feature/conflict", "feat: conflict", { "README.md": "# Conflict\n" }],
]) {
  sh(repo, "checkout", "-q", "-b", branch, "main");
  commit(repo, message, files);
}
sh(repo, "checkout", "-q", "main");
commit(repo, "main moves", { "README.md": "# Example main\n" });
sh(fixture, "clone", "-q", "--bare", repo, join(fixture, "github.git"));
sh(fixture, "clone", "-q", join(fixture, "github.git"), join(fixture, "ghwork"));
// rel: a registered checkout for the manual release, released at v1.2.0 with two commits since,
// and rel.git its "GitHub". pkg-*: the package.json cases of syncPackageVersion.
const rel = join(fixture, "rel");
mkdirSync(rel, { recursive: true });
sh(rel, "init", "-q", "-b", "main");
commit(rel, "initial", {
  "README.md": "# Rel\n",
  ".revisor-version": "1.2.0\n",
  "package.json": '{\n  "name": "widget",\n  "version": "1.2.0",\n  "private": true\n}\n',
});
sh(rel, "tag", "-a", "v1.2.0", "-m", "v1.2.0");
const relFirst = commit(rel, "feat: ping @everyone and <@123>   twice", { "src/a.js": "export const a = 1;\n" });
const relSecond = commit(rel, "fix: second", { "src/b.js": "export const b = 2;\n" });
sh(fixture, "clone", "-q", "--bare", rel, join(fixture, "rel.git"));
// Registration keeps .revisor-version out of the working tree's changes (prepareLocalVersionFile).
sh(rel, "update-index", "--skip-worktree", ".revisor-version");
const fresh = join(fixture, "fresh");
mkdirSync(fresh, { recursive: true });
sh(fresh, "init", "-q", "-b", "main");
commit(fresh, "initial", { "README.md": "# Fresh\n" });
for (const [name, text, track] of [
  ["untracked", '{ "version": "1.0.0" }\n', false],
  ["invalid", "{ nope\n", true],
  ["noversion", '{ "name": "x" }\n', true],
  ["current", '{ "version": "2.0.0" }\n', true],
  ["compact", '{"version":"1.0.0"}\n', true],
  ["synced", '{\n  "name": "x",\n  "version": "1.0.0"\n}\n', true],
]) {
  const dir = join(fixture, `pkg-${name}`);
  mkdirSync(dir, { recursive: true });
  sh(dir, "init", "-q", "-b", "main");
  commit(dir, "initial", { "README.md": "# Pkg\n" });
  write(join(dir, "package.json"), text);
  if (track) commit(dir, "add package.json", {});
}
mkdirSync(join(fixture, "home"), { recursive: true });
const configEnv = (root) => ({
  REVISOR_CONFIG_PATH: join(root, "home", "revisor-config.json"),
  REVISOR_MASTER_KEY: `parity-${"m".repeat(24)}`,
  HOME: join(root, "home"),
});
config.writeGitHubAppCredentials({
  appId: "12345",
  privateKey: ["-----BEGIN PRIVATE KEY-----", "A".repeat(64), "-----END PRIVATE KEY-----"].join("\n"),
}, configEnv(fixture));

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) {
  cpSync(fixture, root, { recursive: true });
  // Only the environment of the publish calls reaches this file (HOME), so plain fixture git is unaffected.
  write(join(root, "home", ".gitconfig"),
    `[url "${root}/github.git"]\n\tinsteadOf = https://github.com/Example/Widget.git\n`);
}

// ---- the two sides ----

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["merge"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native merge exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

function errorJson(error) {
  const out = { name: error?.name ?? "Error", message: error?.message ?? String(error) };
  if (Number.isInteger(error?.exitCode)) out.exitCode = error.exitCode;
  if (Array.isArray(error?.conflictedPaths)) out.conflictedPaths = error.conflictedPaths;
  return out;
}
async function settle(run) {
  try {
    return { result: await run() };
  } catch (error) {
    return { error: errorJson(error) };
  }
}

// The GitHub App stand-in: a fixed token and recorded Release calls.
function fakeClient(fake, calls) {
  return () => ({
    installationToken: async (repository) => {
      if (fake.tokenError) {
        const error = new RevisorError(fake.tokenError);
        if (fake.tokenErrorStatus) {
          error.status = fake.tokenErrorStatus;
          error.apiPath = `/repos/${repository}/installation`;
        }
        throw error;
      }
      return fake.token ?? "token-for-tests";
    },
    releaseByTag: async (repository, tag) => {
      calls.push(["releaseByTag", repository, tag]);
      return Object.hasOwn(fake, "release") ? fake.release : null;
    },
    createRelease: async (repository, release) => {
      calls.push(["createRelease", repository, release]);
      if (fake.createError) throw new RevisorError(fake.createError);
      return fake.createdUrl === undefined ? {} : { html_url: fake.createdUrl };
    },
  });
}
// git against the local "GitHub": the GitHub URL becomes fake.github.
function fakeRemoteGit(fake, calls) {
  return async ({ cwd, args: gitArgs, token, authorizedPublication = true }) => {
    calls.push({ args: gitArgs, token, authorizedPublication });
    const local = gitArgs.map((arg) => (arg.startsWith("https://github.com/") ? fake.github : arg));
    return workspace.git(cwd, local);
  };
}
function recordingPush({ pushError }, pushes) {
  return (request) => plainPublication.pushWithLocalCredentials({
    ...request,
    runPush: async ({ cwd, args: pushArgs }) => {
      pushes.push({ cwd, args: pushArgs });
      if (pushError) throw new RevisorError(pushError);
      return "";
    },
  });
}
const publishedReader = (published) => async () => {
  if (published && typeof published === "object") throw new RevisorError(published.error);
  return published;
};

const nodeCalls = {
  isReleaseTag: (tag) => releaseVersion.isReleaseTag(tag),
  latestReleaseTag: (tags) => releaseVersion.latestReleaseTag(tags),
  nextManualReleaseTag: (current, kind) => releaseVersion.nextManualReleaseTag(current, kind),
  classifyReleaseKind: (previous, next) => releaseVersion.classifyReleaseKind(previous, next),
  selectReleaseTag: (options) => releaseVersion.selectReleaseTag(options),
  composeReleaseNotes: (options) => releaseNotes.composeReleaseNotes(options),
  composeManualReleaseNotes: (options) => releaseNotes.composeManualReleaseNotes(options),
  resolveVersionRootPath: (repository) => versionRoot.resolveVersionRootPath(repository),
  inspectLocalVersionState: (root) => localVersion.inspectLocalVersionState(root),
  prepareRegisteredVersionFile: (root) => localVersion.prepareRegisteredVersionFile(root),
  initializeLocalVersion: async (root, baseRef, version) => {
    let bootstrap = null;
    const written = await localVersion.initializeLocalVersion(root, baseRef, version, {
      onBootstrapCommitted: async (commitInfo) => { bootstrap = commitInfo; },
    });
    return { version: written, bootstrap };
  },
  assertLocalVersionUnchanged: (root, base, head) => localVersion.assertLocalVersionUnchanged(root, base, head),
  assertLocalVersionUnchangedAgainstRegisteredBase: (repository, refs) =>
    localVersion.assertLocalVersionUnchangedAgainstRegisteredBase(repository, refs),
  listLocalReleaseTags: (root, baseRef) => gitPublication.listLocalReleaseTags(root, baseRef),
  listRemoteReleaseTags: async ({ fake, ...options }) => {
    const remoteCalls = [];
    const tags = await gitPublication.listRemoteReleaseTags({ ...options, runRemoteGit: fakeRemoteGit(fake, remoteCalls) });
    return { tags, remoteCalls };
  },
  rememberPreparedMerge: (root, id, sha) => gitPublication.rememberPreparedMerge(root, id, sha),
  forgetPreparedMerge: (root, id, sha) => gitPublication.forgetPreparedMerge(root, id, sha),
  forgetPreparedReleaseTag: (root, tag, sha) => gitPublication.forgetPreparedReleaseTag(root, tag, sha),
  findPreparedMerge: (root, id) => gitPublication.findPreparedMerge(root, id),
  createLocalReleaseTag: (options) => gitPublication.createLocalReleaseTag(options),
  pushPublishedCommit: async ({ fake, ...options }) => {
    const remoteCalls = [];
    const outcome = await settle(() => gitPublication.pushPublishedCommit({ ...options, runRemoteGit: fakeRemoteGit(fake, remoteCalls) }));
    return { ...(outcome.error ? { error: outcome.error } : {}), remoteCalls };
  },
  pushReleaseAtomically: async ({ fake, ...options }) => {
    const remoteCalls = [];
    const outcome = await settle(() => gitPublication.pushReleaseAtomically({ ...options, runRemoteGit: fakeRemoteGit(fake, remoteCalls) }));
    return { ...(outcome.error ? { error: outcome.error } : {}), remoteCalls };
  },
  resolvePublishRemoteUrl: (options) => plainPublication.resolvePublishRemoteUrl(options),
  pushWithLocalCredentials: async ({ pushError, ...options }) => {
    const pushes = [];
    await recordingPush({ pushError }, pushes)(options);
    return { pushes };
  },
  classifyPreparedMerge: ({ published, ...options }) =>
    preparedMerge.classifyPreparedMerge({ ...options, readPublishedBase: publishedReader(published) }),
  readPublishedBaseSha: async ({ fake, ...options }) => {
    const remoteCalls = [];
    const sha = await preparedMerge.readPublishedBaseSha({
      ...options, createClient: fakeClient(fake, []), runRemoteGit: fakeRemoteGit(fake, remoteCalls),
    });
    return { sha, remoteCalls };
  },
  prepareRelease: (options) => releasePreparation.prepareRelease(options),
  publishWithoutGitHub: (options) => deferredPublication.publishWithoutGitHub(options),
  publishWithGitHubWorkflow: async ({ pushError, ...options }) => {
    const pushes = [];
    const result = await workflowPublication.publishWithGitHubWorkflow({ ...options, push: recordingPush({ pushError }, pushes) });
    return { result, pushes };
  },
  publishMergedPullRequest: async ({ fake = {}, pushError, ...options }) => {
    const clientCalls = [];
    const pushes = [];
    const outcome = await settle(() => releasePublisher.publishMergedPullRequest({
      ...options,
      createClient: fakeClient(fake, clientCalls),
      publishGitHubWorkflow: (request) => workflowPublication.publishWithGitHubWorkflow({ ...request, push: recordingPush({ pushError }, pushes) }),
    }));
    return { ...outcome, clientCalls, pushes };
  },
  squashMergeLocalPullRequest: async ({ fake = {}, scan = {}, publishError = null, published = null, ...options }) => {
    const clientCalls = [];
    const remoteCalls = [];
    const logs = [];
    const events = [];
    const scans = [];
    const publishes = [];
    const reconciles = [];
    const outcome = await settle(() => localMerge.squashMergeLocalPullRequest({
      ...options,
      scan: async ({ diffBase }) => { scans.push(diffBase); return scan; },
      publish: async (request) => {
        publishes.push({
          expectedBaseSha: request.expectedBaseSha,
          mergeCommitSha: request.mergeCommitSha,
          preparedTag: request.preparedTag ?? null,
          deferPush: request.deferPush ?? false,
        });
        if (typeof publishError === "string") throw new RevisorError(publishError);
        if (publishError) throw new BaseMovedError(publishError.message);
        return releasePublisher.publishMergedPullRequest({ ...request, createClient: fakeClient(fake, clientCalls) });
      },
      readPublishedBase: publishedReader(published),
      log: (message) => logs.push(message),
      logEvent: (event, detail, { level = "info" } = {}) => events.push([event, detail, level]),
      reconcileBase: (input) => {
        reconciles.push(input.baseRef);
        return baseReconcile.reconcileBaseWithRemote({
          ...input,
          createClient: fakeClient(fake, []),
          runRemoteGit: fakeRemoteGit(fake, remoteCalls),
        });
      },
    }));
    return { ...outcome, logs, events, scans, publishes, reconciles, clientCalls, remoteCalls };
  },
};

// The Node twin of publish_pending in native/src/tools/merge_runner.cpp.
nodeCalls.publishPendingPublications = async ({ repositories = [], pullRequests = [], repository = null, mergeRoots = {}, answers = [], env = {} }) => {
  const publishes = [];
  const updates = [];
  let next = 0;
  const store = {
    listRepositories: async () => JSON.parse(JSON.stringify(repositories)),
    listPullRequests: async () => JSON.parse(JSON.stringify(pullRequests)),
    updatePullRequest: async (id, patch) => {
      // publishedAt is the wall clock on the Node side.
      const at = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/.test(patch.publishedAt) ? "<now>" : patch.publishedAt;
      updates.push({ id, patch: { ...patch, publishedAt: at } });
    },
  };
  const outcome = await settle(() => publishPending.publishPendingPublications({
    store,
    repository,
    env,
    resolveMergeRoot: (candidate) => mergeRoots[candidate.repository],
    publish: async (request) => {
      publishes.push({
        repository: request.repository,
        pullRequest: request.pullRequest,
        expectedBaseSha: request.expectedBaseSha,
        mergeCommitSha: request.mergeCommitSha,
        preparedTag: request.preparedTag ?? null,
      });
      const answer = answers[next++];
      if (!answer) throw new RevisorError("no answer");
      if (answer.throw) throw new RevisorError(answer.throw);
      return answer;
    },
  }));
  return { ...outcome, publishes, updates };
};

// The Node twins of the manual release calls in native/src/tools/merge_runner.cpp.
nodeCalls.resolveManualReleaseChannel = (options) => releaseChannel.resolveManualReleaseChannel(options);
nodeCalls.syncPackageVersion = (options) => packageVersion.syncPackageVersion({ ...options, runGit: workspace.git });
nodeCalls.collectRepositoryChanges = ({ pullRequests = [], ...options }) => repositoryChanges.collectRepositoryChanges({
  ...options,
  store: { listPullRequests: async () => JSON.parse(JSON.stringify(pullRequests)) },
  runGit: workspace.git,
  listTags: gitPublication.listLocalReleaseTags,
});
function releaseFakes({ fake = {}, pushError, notifyError }, record) {
  return {
    createClient: fakeClient(fake, record.clientCalls),
    getRemoteTags: (options) => gitPublication.listRemoteReleaseTags({ ...options, runRemoteGit: fakeRemoteGit(fake, record.remoteCalls) }),
    push: (request) => gitPublication.pushReleaseAtomically({ ...request, runRemoteGit: fakeRemoteGit(fake, record.remoteCalls) }),
    pushPlain: recordingPush({ pushError }, record.pushes),
    notify: async ({ env: _env, ...event }) => {
      const at = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/.test(event.publishedAt) ? "<now>" : event.publishedAt;
      record.notices.push({ ...event, publishedAt: at });
      if (notifyError) throw new Error(notifyError);
    },
  };
}
const releaseRecord = () => ({ clientCalls: [], remoteCalls: [], pushes: [], notices: [] });
nodeCalls.publishManualRelease = async ({ fake, pushError, notifyError, ...options }) => {
  const record = releaseRecord();
  const outcome = await settle(() => manualRelease.publishManualRelease({
    ...options, ...releaseFakes({ fake, pushError, notifyError }, record),
  }));
  return { ...outcome, ...record };
};
nodeCalls.releaseService = async ({ repositories = [], pullRequests = [], method, args: methodArgs = [], fake, pushError, notifyError, env = {} }) => {
  const record = releaseRecord();
  const advances = [];
  const store = {
    path: "/state/revisor.db",
    listRepositories: async () => JSON.parse(JSON.stringify(repositories)),
    getRepository: async (name) => JSON.parse(JSON.stringify(repositories.find((r) => r.repository === name) ?? null)),
    listPullRequests: async () => JSON.parse(JSON.stringify(pullRequests)),
  };
  const service = new releaseService.ReleaseService({
    store,
    publicationCoordinator: new PublicationCoordinator(),
    env,
    publish: (request) => manualRelease.publishManualRelease({ ...request, ...releaseFakes({ fake, pushError, notifyError }, record) }),
    advanceMergeBase: async ({ repository, statePath, baseRef, parentSha, bootstrapSha }) => {
      advances.push({ repository: repository.repository, statePath, baseRef,
        parent: /^[0-9a-f]{40}$/.test(parentSha), bootstrap: /^[0-9a-f]{40}$/.test(bootstrapSha) });
      return { status: "advanced" };
    },
  });
  const outcome = await settle(() => service[method](...methodArgs));
  return { ...outcome, ...record, advances };
};

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return { value: value === undefined ? null : JSON.parse(JSON.stringify(value)) };
  } catch (error) {
    return { error: errorJson(error) };
  }
}

// ---- steps ----

const ROOT = "$root";
const fill = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
const mask = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(root, "<root>")
  .replace(/(refs\/revisor\/[a-z-]+\/)[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}/g, "$1<uuid>")
  .replace(/revisor-squash-merge-[A-Za-z0-9]+/g, "revisor-squash-merge-<scratch>"));

const NAME = "Example/Widget";
const merge = `${ROOT}/merge`;
const env = (root) => ({ ...configEnv(root), PATH: process.env.PATH, GIT_CONFIG_NOSYSTEM: "1" });
const gh = (root) => ({ github: `${root}/github.git` });
const rev = (root, path, ref) => sh(`${root}/${path}`, "rev-parse", ref);
const repository = (root) => ({ repository: NAME, rootPath: `${root}/merge`, registeredRootPath: `${root}/repo` });
const squashTree = (root, head, message = "squash") =>
  sh(`${root}/merge`, "commit-tree", "-p", "main", "-m", message, `${head}^{tree}`);
const localPr = (root, id, headRef, extra = {}) => ({
  id, number: Number(id.replace(/\D/g, "")), headRef, baseRef: "main", status: "open", checkStatus: "test_ok",
  reviewedHeadSha: rev(root, "merge", headRef), title: `Land ${headRef}`, body: `Lands ${headRef}.\n`, ...extra,
});
const syncGitHub = (root) => sh(`${root}/merge`, "push", "-q", "-f", `${root}/github.git`, "main");

const steps = [
  // ---- release versions and notes ----
  ...["v1.2.3", "v0.0.0", "1.2.3", "v01.2.3", "v1.2", "v1.2.3-rc", "", "v9007199254740993.0.0"].map((tag) => ["isReleaseTag", [tag]]),
  ["latestReleaseTag", [[]]],
  ["latestReleaseTag", [["v1.2.3", "v1.10.0", "v1.9.9", "junk", "v1.10.0", "v01.0.0"]]],
  ["latestReleaseTag", [["v9007199254740993.0.0", "v2.0.0"]]],
  ["nextManualReleaseTag", ["1.2.3", "minor"]],
  ["nextManualReleaseTag", ["v1.2.3", "major"]],
  ["nextManualReleaseTag", ["1.2.3", "patch"]],
  ["nextManualReleaseTag", ["1.2", "minor"]],
  ["nextManualReleaseTag", ["9007199254740991.0.0", "major"]],
  ["classifyReleaseKind", [null, "v0.1.0"]],
  ["classifyReleaseKind", ["v0.1.0", "v1.0.0"]],
  ["classifyReleaseKind", ["v0.1.0", "v0.2.0"]],
  ["classifyReleaseKind", ["v0.1.0", "v0.1.1"]],
  ["classifyReleaseKind", ["v0.1.0", "v0.3.0"]],
  ["classifyReleaseKind", ["v0.1", "v0.2.0"]],
  ["classifyReleaseKind", ["v0.1.0", "0.2.0"]],
  ["selectReleaseTag", [{ releasedTags: [], localVersion: "uninitialized" }]],
  ["selectReleaseTag", [{ releasedTags: [], localVersion: "0.1.0" }]],
  ["selectReleaseTag", [{ releasedTags: ["v0.1.0"], localVersion: "0.1.0" }]],
  ["selectReleaseTag", [{ releasedTags: ["v0.1.0"], localVersion: "0.2.0" }]],
  ["selectReleaseTag", [{ releasedTags: ["v0.1.0", "v0.2.0"], localVersion: "1.0.0" }]],
  ["selectReleaseTag", [{ releasedTags: ["v0.1.0"], localVersion: "0.1.1" }]],
  ["selectReleaseTag", [{ releasedTags: ["v0.1.0"], localVersion: "x" }]],
  ["composeReleaseNotes", [{ repository: NAME, tag: "v1.0.0", previousTag: null, kind: "initial" }]],
  ["composeReleaseNotes", [{ repository: NAME, tag: "v0.2.0", previousTag: "v0.1.0", kind: "minor",
    changes: [{ sha: "a".repeat(40), subject: "feat: *bold* [link] <tag> `code` \\ _x_" }, { sha: "b", subject: "fix" }] }]],
  ["composeReleaseNotes", [{ repository: NAME, tag: "v1.0.0", previousTag: "v0.2.0", kind: "major", changes: [] }]],
  ["composeReleaseNotes", [{ repository: "Ex ample/Wid#get", tag: "v1.0.0", previousTag: "v0.2.0", kind: "major" }]],
  ["composeReleaseNotes", [{ repository: "bad", tag: "v1.0.0", previousTag: "v0.2.0", kind: "major" }]],
  ["composeReleaseNotes", [{ repository: NAME, tag: "v0.1.1", previousTag: "v0.1.0", kind: "patch" }]],
  ["composeReleaseNotes", [{ repository: NAME, tag: "v0.2.0", kind: "minor" }]],
  ["composeManualReleaseNotes", [{ title: "Big one", body: "  Lots of things.\n\n", repository: NAME, currentVersion: "0.2.0",
    tag: "v1.0.0", previousTag: "v0.2.0", kind: "major", commitSha: "c".repeat(40) }]],
  ["composeManualReleaseNotes", [{ title: "First", body: "", repository: NAME, currentVersion: "v0.1.0",
    tag: "v0.2.0", kind: "minor", commitSha: "d".repeat(40) }]],
  ["composeManualReleaseNotes", [{ title: "x", body: "", repository: NAME, currentVersion: "0.1.0", tag: "v0.1.1", kind: "patch", commitSha: "e" }]],
  ["resolveVersionRootPath", [{ rootPath: "/a", registeredRootPath: "/b" }]],
  ["resolveVersionRootPath", [{ rootPath: "/a" }]],
  ["resolveVersionRootPath", [{ rootPath: "/a", registeredRootPath: "  " }]],
  ["resolveVersionRootPath", [{ rootPath: "/a", registeredRootPath: null }]],
  ["resolveVersionRootPath", [{ rootPath: "" }]],
  ["resolveVersionRootPath", [{}]],

  // ---- .revisor-version in the registered checkout ----
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  ["inspectLocalVersionState", [`${ROOT}/missing`]],
  ["prepareRegisteredVersionFile", [`${ROOT}/repo`]],
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.1"]],
  ["initializeLocalVersion", [`${ROOT}/repo`, "develop", "0.1.0"]],
  { shell: (root) => { write(join(root, "repo", ".revisor-version"), "stray\n"); } },
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.1.0"]],
  { shell: (root) => { rmSync(join(root, "repo", ".revisor-version")); } },
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.1.0"]],
  { git: (root) => [`${root}/repo`, "log", "--format=%H %an %ae %s", "-2", "main"] },
  { git: (root) => [`${root}/repo`, "ls-files", "-t", "--", ".revisor-version"] },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.2.0"]],
  ["prepareRegisteredVersionFile", [`${ROOT}/repo`]],
  { shell: (root) => { write(join(root, "repo", ".revisor-version"), "uninitialized\n"); } },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.1.0"]],
  { shell: (root) => { write(join(root, "repo", ".revisor-version"), "not a version\n"); } },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  ["prepareRegisteredVersionFile", [`${ROOT}/repo`]],
  ["initializeLocalVersion", [`${ROOT}/repo`, "main", "0.1.0"]],
  { shell: (root) => { write(join(root, "repo", ".revisor-version"), "0.1.0\n"); } },
  { call: (root) => ["assertLocalVersionUnchanged", [`${root}/repo`, rev(root, "repo", "main"), rev(root, "repo", "feature/one")]] },
  { call: (root) => ["assertLocalVersionUnchanged", [`${root}/repo`, rev(root, "repo", "main"), rev(root, "repo", "feature/version")]] },
  ["assertLocalVersionUnchanged", [`${ROOT}/repo`, "main", "feature/one"]],
  ["assertLocalVersionUnchangedAgainstRegisteredBase", [{ rootPath: `${ROOT}/merge`, registeredRootPath: `${ROOT}/repo` }, { baseRef: "main", headRef: "feature/one" }]],
  ["assertLocalVersionUnchangedAgainstRegisteredBase", [{ rootPath: `${ROOT}/repo` }, { baseRef: "main", headRef: "feature/version" }]],
  ["assertLocalVersionUnchangedAgainstRegisteredBase", [{ rootPath: `${ROOT}/repo` }, { baseRef: "main", headRef: "../x" }]],
  ["assertLocalVersionUnchangedAgainstRegisteredBase", [{ rootPath: `${ROOT}/repo` }, { baseRef: "main", headRef: "feature/none" }]],
  // The merge repository and GitHub start from the bootstrapped checkout.
  { shell: (root) => {
    sh(root, "clone", "-q", `${root}/repo`, `${root}/merge`);
    sh(`${root}/merge`, "fetch", "-q", "origin", "+refs/heads/feature/*:refs/heads/feature/*");
    syncGitHub(root);
  } },

  // ---- release tags and the prepared-merge ref ----
  ["listLocalReleaseTags", [merge, "main"]],
  { call: (root) => ["createLocalReleaseTag", [{ rootPath: merge, mergeCommitSha: rev(root, "merge", "main"), tag: "v0.1.0", message: "v0.1.0: first" }]] },
  { call: (root) => ["createLocalReleaseTag", [{ rootPath: merge, mergeCommitSha: rev(root, "merge", "main").toUpperCase(), tag: "v0.1.0", message: "again" }]] },
  { call: (root) => ["createLocalReleaseTag", [{ rootPath: merge, mergeCommitSha: rev(root, "merge", "feature/one"), tag: "v0.1.0", message: "moved" }]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "--format=%(refname) %(objecttype) %(*objectname) %(taggername) %(taggeremail) %(contents:subject)", "refs/tags"] },
  { shell: (root) => { sh(`${root}/merge`, "tag", "v1.0", "main"); sh(`${root}/merge`, "tag", "v7.0.0", "feature/one"); } },
  ["listLocalReleaseTags", [merge, "main"]],
  ["listLocalReleaseTags", [merge, "nope"]],
  { shell: (root) => { sh(`${root}/merge`, "tag", "-d", "v1.0"); sh(`${root}/merge`, "tag", "-d", "v7.0.0"); } },
  { call: (root) => ["listRemoteReleaseTags", [{ repository: NAME, rootPath: merge, token: "t-1", env: env(root), fake: gh(root) }]] },
  { shell: (root) => { sh(`${root}/merge`, "push", "-q", `${root}/github.git`, "v0.1.0"); } },
  { call: (root) => ["listRemoteReleaseTags", [{ repository: NAME, rootPath: merge, token: "t-1", env: env(root), fake: gh(root) }]] },
  ["findPreparedMerge", [merge, "lpr_1"]],
  { call: (root) => ["rememberPreparedMerge", [merge, "lpr_1", rev(root, "merge", "main")]] },
  ["findPreparedMerge", [merge, "lpr_1"]],
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor"] },
  { call: (root) => ["forgetPreparedMerge", [merge, "lpr_1", rev(root, "merge", "feature/one")]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor"] },
  { call: (root) => ["forgetPreparedMerge", [merge, "lpr_1", rev(root, "merge", "main")]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor"] },
  { call: (root) => ["rememberPreparedMerge", [merge, 5, rev(root, "merge", "feature/two")]] },
  ["findPreparedMerge", [merge, 5]],
  ["findPreparedMerge", [merge, "5"]],
  { shell: (root) => {
    const m = `${root}/merge`;
    sh(m, "update-ref", "refs/heads/legacy", sh(m, "commit-tree", "-p", "main", "-m", "legacy\n\nRevisor-Local-PR: lpr_7", "feature/three^{tree}"));
    sh(m, "tag", "v0.2.0", "legacy");
  } },
  ["findPreparedMerge", [merge, "lpr_7"]],
  { shell: (root) => { sh(`${root}/merge`, "tag", "v0.3.0", "legacy"); } },
  ["findPreparedMerge", [merge, "lpr_7"]],
  ["forgetPreparedReleaseTag", [merge, "v0.3", "x"]],
  { call: (root) => ["forgetPreparedReleaseTag", [merge, "v0.3.0", rev(root, "merge", "main")]] },
  { call: (root) => ["forgetPreparedReleaseTag", [merge, "v0.3.0", rev(root, "merge", "legacy").toUpperCase()]] },
  ["forgetPreparedReleaseTag", [merge, "v9.0.0", "x"]],
  { call: (root) => ["forgetPreparedReleaseTag", [merge, "v0.2.0", rev(root, "merge", "legacy")]] },
  { shell: (root) => { sh(`${root}/merge`, "branch", "-q", "-D", "legacy"); } },

  // ---- the checked push to GitHub ----
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: squashTree(root, "feature/one", "squash one"), token: "t-2", env: env(root), fake: gh(root) }]] },
  { git: (root) => [`${root}/github.git`, "log", "--format=%H %s", "-2", "main"] },
  // The same push again: GitHub already contains it, nothing moves.
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: squashTree(root, "feature/one", "squash one"), token: "t-2", env: env(root), fake: gh(root) }]] },
  // GitHub moved independently.
  { shell: (root) => {
    sh(root, "init", "-q", "-b", "main", `${root}/other`);
    commit(`${root}/other`, "unrelated", { "OTHER.md": "other\n" });
    sh(root, "clone", "-q", "--bare", `${root}/other`, `${root}/other.git`);
    const w = `${root}/ghwork`;
    sh(w, "fetch", "-q", `${root}/github.git`, "main");
    sh(w, "reset", "-q", "--hard", "FETCH_HEAD");
    commit(w, "on GitHub", { "GITHUB.md": "remote\n" });
    sh(w, "push", "-q", `${root}/github.git`, "HEAD:main");
  } },
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: squashTree(root, "feature/two", "squash two"), token: "t-2", env: env(root), fake: gh(root) }]] },
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: squashTree(root, "feature/two", "squash two"), token: "t-2", env: env(root), fake: { github: `${root}/other.git` } }]] },
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "gone", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: rev(root, "merge", "main"), token: "t-2", env: env(root), fake: gh(root) }]] },
  { shell: (root) => { syncGitHub(root); } },
  // With a tag: an atomic push of the branch and the tag.
  { call: (root) => {
    const sha = squashTree(root, "feature/two", "squash two");
    sh(`${root}/merge`, "tag", "-a", "v0.4.0", sha, "-m", "v0.4.0");
    return ["pushReleaseAtomically", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
      mergeCommitSha: sha, tag: "v0.4.0", token: "t-3", env: env(root), fake: gh(root) }]];
  } },
  { git: (root) => [`${root}/github.git`, "for-each-ref", "--format=%(refname) %(*objectname) %(objectname)", "refs/heads", "refs/tags"] },
  { call: (root) => ["pushReleaseAtomically", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: squashTree(root, "feature/two", "squash two"), token: "t-3", env: env(root), fake: gh(root) }]] },
  { call: (root) => {
    const sha = squashTree(root, "feature/three", "squash three");
    sh(`${root}/merge`, "tag", "-f", "-a", "v0.4.0", sha, "-m", "v0.4.0 moved");
    return ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
      mergeCommitSha: sha, tag: "v0.4.0", token: "t-3", env: env(root), fake: gh(root) }]];
  } },
  { shell: (root) => { sh(`${root}/merge`, "tag", "-d", "v0.4.0"); } },
  // An empty GitHub repository: the first publication creates the branch.
  { shell: (root) => { sh(root, "init", "-q", "--bare", `${root}/empty.git`); } },
  { call: (root) => ["pushPublishedCommit", [{ repository: NAME, rootPath: merge, baseRef: "main", expectedBaseSha: rev(root, "merge", "main"),
    mergeCommitSha: rev(root, "merge", "main"), token: "t-4", env: env(root), fake: { github: `${root}/empty.git` } }]] },
  { git: (root) => [`${root}/empty.git`, "for-each-ref"] },

  // ---- the GitHub Workflow push ----
  ["resolvePublishRemoteUrl", [{ repository: NAME, registeredRootPath: `${ROOT}/repo` }]],
  ["resolvePublishRemoteUrl", [{ repository: NAME }]],
  ["resolvePublishRemoteUrl", [{ repository: "bad" }]],
  { shell: (root) => { sh(`${root}/repo`, "remote", "add", "origin", "git@github.com:Example/Widget.git"); } },
  ["resolvePublishRemoteUrl", [{ repository: NAME, registeredRootPath: `${ROOT}/repo` }]],
  { shell: (root) => { sh(`${root}/repo`, "remote", "set-url", "origin", "https://github.com/Someone/Else.git"); } },
  ["resolvePublishRemoteUrl", [{ repository: NAME, registeredRootPath: `${ROOT}/repo` }]],
  { shell: (root) => { sh(`${root}/repo`, "remote", "set-url", "origin", "https://example.invalid/Example/Widget.git"); } },
  ["resolvePublishRemoteUrl", [{ repository: NAME, registeredRootPath: `${ROOT}/repo` }]],
  { shell: (root) => { sh(`${root}/repo`, "remote", "set-url", "origin", "https://github.com/example/widget"); } },
  ["pushWithLocalCredentials", [{ repository: NAME, rootPath: merge, registeredRootPath: `${ROOT}/repo`, baseRef: "main", mergeCommitSha: "f".repeat(40) }]],
  ["pushWithLocalCredentials", [{ repository: NAME, rootPath: merge, baseRef: "main", mergeCommitSha: "f".repeat(40), tag: "v1.0.0" }]],
  ["pushWithLocalCredentials", [{ repository: NAME, rootPath: merge, baseRef: "main", mergeCommitSha: "f".repeat(40), pushError: "no credentials" }]],

  // ---- the prepared-merge decision ----
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: squashTree(root, "feature/three"), tag: null }, baseSha: rev(root, "merge", "main").toUpperCase(), env: env(root) }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: squashTree(root, "feature/three"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: { error: "token=secret" } }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: rev(root, "merge", "main"), tag: "v0.1.0" }, baseSha: "0".repeat(40), env: env(root), published: rev(root, "merge", "main") }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: rev(root, "merge", "main~1"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: rev(root, "merge", "main") }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: squashTree(root, "feature/three"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: rev(root, "merge", "main") }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: squashTree(root, "feature/three"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: "1".repeat(40) }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: squashTree(root, "feature/three"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: null }]] },
  { call: (root) => ["classifyPreparedMerge", [{ repository: repository(root), pullRequest: { id: "lpr_3", baseRef: "main" },
    prepared: { mergeCommitSha: rev(root, "merge", "main~2"), tag: null }, baseSha: "0".repeat(40), env: env(root), published: null }]] },
  { call: (root) => ["readPublishedBaseSha", [{ repository: repository(root), baseRef: "main", env: env(root), fake: gh(root) }]] },
  { call: (root) => ["readPublishedBaseSha", [{ repository: repository(root), baseRef: "nope", env: env(root), fake: gh(root) }]] },
  { call: (root) => ["readPublishedBaseSha", [{ repository: repository(root), baseRef: "main", env: env(root), fake: { ...gh(root), tokenError: "denied" } }]] },

  // ---- release preparation and the three publication paths ----
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: rev(root, "merge", "main"), localVersion: "uninitialized", releasedTags: [] }]] },
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: rev(root, "merge", "main"), localVersion: "0.1.0", releasedTags: ["v0.1.0"] }]] },
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: squashTree(root, "feature/two", "squash two"), localVersion: "0.5.0", releasedTags: ["v0.1.0"] }]] },
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: squashTree(root, "feature/two", "squash two"), localVersion: "0.1.0", releasedTags: ["v0.1.0"], preparedTag: "v0.2.0" }]] },
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: squashTree(root, "feature/two", "squash two"), localVersion: "0.1.0", releasedTags: ["v0.1.0"], preparedTag: "v0.1.1" }]] },
  { call: (root) => ["prepareRelease", [{ repository: repository(root), mergeCommitSha: squashTree(root, "feature/two", "squash two"), localVersion: "2.0.0", releasedTags: ["v0.1.0"] }]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "--format=%(refname) %(*objectname) %(contents:subject)", "refs/tags"] },
  { shell: (root) => { sh(`${root}/merge`, "tag", "-d", "v0.2.0"); } },
  { call: (root) => ["publishWithoutGitHub", [{ repository: repository(root), pullRequest: { id: "lpr_4", baseRef: "main" },
    mergeCommitSha: squashTree(root, "feature/four", "squash four"), localVersion: "0.2.0", reason: "--defer-push was requested." }]] },
  { call: (root) => ["publishWithGitHubWorkflow", [{ repository: repository(root), pullRequest: { id: "lpr_4", baseRef: "main" },
    mergeCommitSha: squashTree(root, "feature/four", "squash four"), preparedTag: "v0.2.0", localVersion: "0.2.0", env: env(root) }]] },
  { call: (root) => ["publishWithGitHubWorkflow", [{ repository: repository(root), pullRequest: { id: "lpr_4", baseRef: "main" },
    mergeCommitSha: squashTree(root, "feature/four", "squash four"), preparedTag: "v0.2.0", localVersion: "0.2.0", env: env(root), pushError: "denied" }]] },
  { shell: (root) => { sh(`${root}/merge`, "tag", "-d", "v0.2.0"); } },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  { shell: (root) => { sh(`${root}/github.git`, "tag", "-d", "v0.4.0"); } },
  // publishMergedPullRequest: deferred by request, the GitHub Workflow, an App that is not installed, then GitHub.
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/four", "squash four"), deferPush: true, env: env(root) }]] },
  { call: (root) => ["publishMergedPullRequest", [{ repository: { ...repository(root), workflow: "github" }, pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/four", "squash four"), env: env(root) }]] },
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/four", "squash four"), env: env(root),
    fake: { tokenError: "GitHub API GET /repos/x/installation returned 404", tokenErrorStatus: 404 } }]] },
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/four", "squash four"), env: env(root),
    fake: { tokenError: "GitHub API GET /repos/x/installation returned 500", tokenErrorStatus: 500 } }]] },
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: rev(root, "merge", "main"), env: env(root) }]] },
  { shell: (root) => { syncGitHub(root); write(join(root, "repo", ".revisor-version"), "0.2.0\n"); } },
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_5", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/four", "squash four"), env: env(root),
    fake: { createdUrl: "https://github.com/Example/Widget/releases/tag/v0.2.0" } }]] },
  { git: (root) => [`${root}/github.git`, "for-each-ref", "--format=%(refname) %(*objectname) %(objectname)", "refs/heads", "refs/tags"] },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  { shell: (root) => { sh(`${root}/merge`, "reset", "-q", "--hard", squashTree(root, "feature/four", "squash four")); } },
  { shell: (root) => { write(join(root, "repo", ".revisor-version"), "0.3.0\n"); } },
  { call: (root) => ["publishMergedPullRequest", [{ repository: repository(root), pullRequest: { id: "lpr_6", baseRef: "main" },
    expectedBaseSha: rev(root, "merge", "main"), mergeCommitSha: squashTree(root, "feature/three", "squash three"), env: env(root),
    fake: { release: { html_url: 42 } } }]] },
  ["inspectLocalVersionState", [`${ROOT}/repo`]],
  { git: (root) => [`${root}/github.git`, "for-each-ref", "--format=%(refname) %(*objectname) %(objectname)", "refs/heads", "refs/tags"] },
  { shell: (root) => { sh(`${root}/merge`, "reset", "-q", "--hard", squashTree(root, "feature/three", "squash three")); } },

  // ---- the local squash merge ----
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one", { status: "merged" }), env: env(root) }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one", { checkStatus: "review_ng", statusReason: "two\nlines" }), env: env(root) }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/version"), env: env(root) }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/conflict"), env: env(root) }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one", { reviewedHeadSha: rev(root, "merge", "feature/two") }), env: env(root) }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one"), env: env(root),
    scan: { status: "findings", totalFindings: 2, failOnSeverity: "high", reason: "secret" } }]] },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one"), env: env(root),
    scan: { status: "error", error: "scanner missing" } }]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor", "refs/heads/main"] },
  // Deferred on request: the merge lands locally and is remembered for publish-pending.
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_10", "feature/one"), env: env(root),
    deferPush: true, scan: { status: "passed" } }]] },
  { git: (root) => [`${root}/merge`, "log", "--format=%H %an %ae%n%B", "-1", "main"] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor"] },
  // Nothing left to land.
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_11", "feature/one"), env: env(root),
    scan: { status: "passed" } }]] },
  // GitHub, after it catches up with the deferred merge.
  { shell: (root) => { syncGitHub(root); write(join(root, "repo", ".revisor-version"), "0.4.0\n"); } },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_12", "feature/two", { body: "" }), env: env(root),
    scan: { status: "skipped" }, fake: { createdUrl: "https://github.com/Example/Widget/releases/tag/v0.4.0" } }]] },
  { git: (root) => [`${root}/github.git`, "log", "--format=%H %s", "-2", "main"] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor", "refs/tags"] },
  // GitHub moved independently: one reconcile and a retry.
  { shell: (root) => {
    const w = `${root}/ghwork`;
    sh(w, "fetch", "-q", `${root}/github.git`, "main");
    sh(w, "reset", "-q", "--hard", "FETCH_HEAD");
    commit(w, "hotfix on GitHub", { "HOTFIX.md": "remote\n" });
    sh(w, "push", "-q", `${root}/github.git`, "HEAD:main");
    // The merge repository has seen the hotfix (an earlier fetch), so the push refuses with BaseMovedError.
    sh(`${root}/merge`, "fetch", "-q", `${root}/github.git`, "main");
  } },
  { shell: (root) => { branchInMerge(root, "feature/six", "src/six.js"); branchInMerge(root, "feature/seven", "src/seven.js"); } },
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_13", "feature/six"), env: env(root),
    scan: { status: "passed" }, fake: gh(root) }]] },
  { git: (root) => [`${root}/merge`, "log", "--format=%H %P %s", "-3", "main"] },
  { git: (root) => [`${root}/github.git`, "log", "--format=%H %s", "-1", "main"] },
  // A prepared merge from an interrupted attempt on the current base is reused.
  { call: (root) => {
    const prepared = squashTree(root, "feature/four", "Land feature/four\n\nRevisor-Local-PR: lpr_14");
    sh(`${root}/merge`, "update-ref", gitPublicationRef("lpr_14"), prepared);
    return ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_14", "feature/four"), env: env(root),
      deferPush: true, scan: { status: "passed" } }]];
  } },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor", "refs/heads/main"] },
  // The publish step fails: the local base stays where it was and the prepared ref remains.
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_15", "feature/seven"), env: env(root),
    scan: { status: "passed" }, publishError: "GitHub said no" }]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor", "refs/heads/main"] },
  // GitHub keeps moving: the retry after the reconcile meets the same refusal and stops.
  { call: (root) => ["squashMergeLocalPullRequest", [{ repository: repository(root), pullRequest: localPr(root, "lpr_15", "feature/seven"), env: env(root),
    scan: { status: "passed" }, publishError: { message: "moved again" }, fake: gh(root) }]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor", "refs/heads/main"] },
  { git: (root) => [`${root}/merge`, "worktree", "list", "--porcelain"] },

  // ---- publish-pending: the merges deferred above (lpr_10, lpr_14), in merge order ----
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor/pending-publish"] },
  { shell: (root) => {
    // A third pending merge with no record, tagged as a prepared release.
    const extra = squashTree(root, "feature/one", "pending without a record");
    sh(`${root}/merge`, "update-ref", pendingRef("lpr_gone"), extra);
    sh(`${root}/merge`, "tag", "v7.0.0", extra);
  } },
  // GitHub is still out of reach for the first, the second fails, the third has no answer.
  { call: () => ["publishPendingPublications", [pendingInput({
    answers: [{ publication: "deferred", deferredReason: "offline" }, { throw: "GitHub said no" }],
  })]] },
  { call: () => ["publishPendingPublications", [pendingInput({ answers: [{ publication: "deferred" }] })]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor/pending-publish"] },
  // GitHub is back: all three go, the records are marked published and the refs are dropped.
  { call: () => ["publishPendingPublications", [pendingInput({
    answers: [
      { publication: "published", releaseTag: "v0.5.0", releaseUrl: "https://github.com/Example/Widget/releases/tag/v0.5.0" },
      { publication: "published", releaseTag: null },
      { publication: "published" },
    ],
  })]] },
  { git: (root) => [`${root}/merge`, "for-each-ref", "refs/revisor/pending-publish"] },
  { call: () => ["publishPendingPublications", [pendingInput({ answers: [] })]] },
  // Another repository, a merge root that is not a repository, and a filter that matches nothing.
  { call: () => ["publishPendingPublications", [pendingInput({
    repositories: [{ repository: "Example/Other", rootPath: `${ROOT}/repo` }, { repository: NAME, rootPath: `${ROOT}/repo` }],
    mergeRoots: { "Example/Other": `${ROOT}/no-such-dir`, [NAME]: `${ROOT}/merge` },
  })]] },
  { call: () => ["publishPendingPublications", [pendingInput({ repository: "example/widget" })]] },
  { call: () => ["publishPendingPublications", [pendingInput({ repository: "Example/None" })]] },

  // ---- the manual release ----
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME }, env: {} }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME, workflow: "github" }, env: {} }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME, workflow: "github" }, env: {}, githubRelease: true }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME, workflow: "github" }, env: {}, githubRelease: false }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME }, env: {}, githubRelease: false }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: "MELPOT/x" }, env: { REVISOR_ORG_WORKFLOWS: "MELPOT=github" }, githubRelease: "yes" }]],
  ["resolveManualReleaseChannel", [{ repository: { repository: NAME }, env: { REVISOR_ORG_WORKFLOWS: "broken" } }]],
  ["syncPackageVersion", [{ rootPath: `${ROOT}/no-such-dir`, version: "1.0.0" }]],
  ...["untracked", "invalid", "noversion", "current", "compact", "synced"].map((name) =>
    ["syncPackageVersion", [{ rootPath: `${ROOT}/pkg-${name}`, version: "2.0.0" }]]),
  { git: (root) => [`${root}/pkg-synced`, "log", "-1", "--format=%s%n%an"] },
  { git: (root) => [`${root}/pkg-synced`, "show", "HEAD:package.json"] },
  ["collectRepositoryChanges", [{ repository: relRepository(), pullRequests: relPullRequests() }]],
  ["collectRepositoryChanges", [{ repository: relRepository(), from: "v1.2.0", to: relFirst, pullRequests: relPullRequests() }]],
  ["collectRepositoryChanges", [{ repository: relRepository(), from: "", pullRequests: [] }]],
  ["collectRepositoryChanges", [{ repository: relRepository(), to: "v1.2.0", pullRequests: [] }]],
  // Refusals before anything moves: the branch, the version, the channel and a leak in the notes.
  ["publishManualRelease", [releaseInput({ repository: { ...relRepository(), baseRef: "develop" } })]],
  ["publishManualRelease", [releaseInput({ expectedVersion: "1.1.0" })]],
  ["publishManualRelease", [releaseInput({ repository: { ...relRepository(), workflow: "github" }, githubRelease: true })]],
  ["publishManualRelease", [releaseInput({ notes: `Keys: ${["AKIA", "ABCDEFGHIJKLMNOP"].join("")}` })]],
  { git: (root) => [`${root}/rel`, "log", "-1", "--format=%s"] },
  { git: (root) => [`${root}/rel`, "tag", "--list"] },
  // Through the App: base and tag pushed atomically, the Release created, .revisor-version written.
  ["publishManualRelease", [releaseInput({})]],
  { git: (root) => [`${root}/rel.git`, "for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags"] },
  { git: (root) => [`${root}/rel`, "show", "HEAD:package.json"] },
  { git: (root) => [`${root}/rel`, "log", "-3", "--format=%s"] },
  // The Release already exists, and a latest release that is not the local one.
  { shell: (root) => sh(`${root}/rel.git`, "tag", "v5.0.0", "main") },
  ["publishManualRelease", [releaseInput({ expectedVersion: "1.3.0" })]],
  { shell: (root) => sh(`${root}/rel.git`, "tag", "-d", "v5.0.0") },
  ["publishManualRelease", [releaseInput({ expectedVersion: "1.3.0", kind: "major", fake: { github: `${ROOT}/rel.git`, release: { html_url: "javascript:alert(1)" } } })]],
  // The GitHub Workflow: a failed push rolls the tag and the package commit back, then a plain push.
  ["publishManualRelease", [releaseInput({ expectedVersion: "2.0.0", repository: { ...relRepository(), workflow: "github" }, pushError: "rejected" })]],
  { git: (root) => [`${root}/rel`, "tag", "--list"] },
  { git: (root) => [`${root}/rel`, "log", "-1", "--format=%s"] },
  ["publishManualRelease", [releaseInput({ expectedVersion: "2.0.0", repository: { ...relRepository(), workflow: "github" }, notifyError: "offline" })]],
  { git: (root) => [`${root}/rel`, "cat-file", "-p", "HEAD:.revisor-version"] },
  // The release service.
  ["releaseService", [serviceInput({ method: "listProjects" })]],
  ["releaseService", [serviceInput({ method: "releaseState", args: [NAME] })]],
  ["releaseService", [serviceInput({ method: "releaseState", args: ["Example/None"] })]],
  ["releaseService", [serviceInput({ method: "initialize", args: ["Example/Fresh", "0.1.0"] })]],
  ["releaseService", [serviceInput({ method: "initialize", args: ["Example/Fresh", "0.1.0"] })]],
  ["releaseService", [serviceInput({ method: "release", args: [NAME, { kind: "minor", expectedVersion: "2.1.0", title: "Via service", notes: "n" }] })]],
  ["releaseService", [serviceInput({ method: "release", args: ["Example/Fresh", { kind: "minor", expectedVersion: "0.1.0", title: "t", notes: "", githubRelease: false }] })]],
  ["releaseService", [serviceInput({ method: "listProjects" })]],
];

function relRepository() {
  return { repository: NAME, id: "repo_rel", rootPath: `${ROOT}/rel`, baseRef: "main" };
}
function relPullRequests() {
  return [
    { repository: NAME, status: "merged", number: 7, title: "First @here", author: "Example Author", mergeCommitSha: relFirst, mergedAt: "2026-12-01T00:00:00.000Z" },
    { repository: NAME, status: "merged", title: null, mergeCommitSha: relSecond },
    { repository: NAME, status: "open", number: 9, mergeCommitSha: relSecond },
    { repository: "Example/Other", status: "merged", number: 10, mergeCommitSha: relSecond },
    { repository: NAME, status: "merged", number: 11, mergeCommitSha: "f".repeat(40) },
  ];
}
function releaseInput(extra) {
  return {
    repository: relRepository(),
    kind: "minor",
    expectedVersion: "1.2.0",
    title: "Spring <@456>",
    notes: "Highlights.\n- one\n- two",
    fake: { github: `${ROOT}/rel.git`, createdUrl: "https://github.com/Example/Widget/releases/tag/v1.3.0" },
    env: env(ROOT),
    ...extra,
  };
}
function serviceInput(extra) {
  return {
    repositories: [relRepository(), { repository: "Example/Fresh", id: "repo_fresh", rootPath: `${ROOT}/fresh`, baseRef: "main", workflow: "github" }],
    pullRequests: relPullRequests(),
    fake: { github: `${ROOT}/rel.git` },
    env: env(ROOT),
    ...extra,
  };
}

function pendingRef(id) {
  return `refs/revisor/pending-publish/${createHash("sha256").update(String(id)).digest("hex")}`;
}

function pendingInput(extra) {
  return {
    repositories: [{ repository: NAME, rootPath: `${ROOT}/repo`, baseRef: "main", workflow: "revisor" }],
    pullRequests: [
      { id: "lpr_10", repository: "example/widget", number: 10, baseRef: "main", releaseTag: "v0.0.9" },
      { id: "lpr_14", repository: NAME, number: 14, baseRef: "main" },
      { id: "lpr_99", repository: "Example/Other", number: 99 },
    ],
    mergeRoots: { [NAME]: `${ROOT}/merge` },
    ...extra,
  };
}

// A feature branch made in the registered checkout from its root commit, then fetched into the
// merge repository (what prepareMergeRepository does for a submitted head).
function branchInMerge(root, branch, file) {
  const r = `${root}/repo`;
  const base = sh(r, "rev-list", "--max-parents=0", "main");
  const tree = `${root}/wt-${branch.replace("/", "-")}`;
  sh(r, "worktree", "add", "-q", "-b", branch, tree, base);
  commit(tree, `feat: ${file}`, { [file]: `export const x = "${file}";\n` });
  sh(r, "worktree", "remove", tree);
  sh(`${root}/merge`, "fetch", "-q", r, `+refs/heads/${branch}:refs/heads/${branch}`);
}

function gitPublicationRef(id) {
  return `refs/revisor/prepared/${createHash("sha256").update(String(id)).digest("hex")}`;
}

const native = new NativeSide();
let passed = 0;
const failures = [];

for (const [index, step] of steps.entries()) {
  if (!Array.isArray(step) && step.shell) {
    for (const root of Object.values(sides)) step.shell(root);
    continue;
  }
  const outcomes = {};
  let label = "step";
  for (const [side, root] of Object.entries(sides)) {
    let outcome;
    if (!Array.isArray(step) && step.git) {
      const [cwd, ...gitArgs] = step.git(root);
      label = `git ${gitArgs[0]}`;
      const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
      outcome = { status: result.status, stdout: result.stdout };
    } else {
      const [name, callArgs] = Array.isArray(step) ? step : step.call(root);
      label = name;
      const filled = fill(callArgs, root);
      outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
    }
    outcomes[side] = mask(outcome, root);
  }
  const same = JSON.stringify(outcomes.node) === JSON.stringify(outcomes.native);
  if (same) passed += 1;
  else failures.push({ index, label, node: outcomes.node, native: outcomes.native });
  if (show) console.log(`${same ? "ok  " : "DIFF"} #${index} ${label} ${JSON.stringify(outcomes.node).slice(0, 200)}`);
}
native.close();

const total = passed + failures.length;
for (const failure of failures) {
  console.error(`DIFF #${failure.index} ${failure.label}\n  node:   ${JSON.stringify(failure.node)}\n  native: ${JSON.stringify(failure.native)}`);
}
console.log(`publish parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
