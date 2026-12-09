// Reads the subject of a quiz out of a registered checkout through git, so only
// committed content becomes material (never an uncommitted working tree).

import { pickFeatureDocs } from "./quiz-selection.mjs";
import { git as defaultGit } from "./workspace.mjs";

export const MAX_MATERIAL_CHARS = 60_000;
const FIXED_DOCS = ["README.md", "spec/architecture.md"];
const MAX_DOMAIN_DOCS = 12;

function truncate(text, budget) {
  return text.length > budget ? `${text.slice(0, budget)}\n(以下省略)` : text;
}

/** Append documents in order until the character budget is spent. */
export function boundDocuments(documents, budget = MAX_MATERIAL_CHARS) {
  const kept = [];
  let remaining = budget;
  for (const document of documents) {
    if (remaining <= 0) break;
    const content = truncate(document.content, remaining);
    kept.push({ path: document.path, content });
    remaining -= content.length;
  }
  return kept;
}

/**
 * Design documents of the repository's base branch for a daily quiz.
 * Returns `null` when the repository has no usable document.
 *
 * @implements SPEC-SERVICE-QUIZ-DAILY
 */
export async function collectDailyMaterial({ repository, date, git = defaultGit }) {
  const ref = repository.baseRef;
  const listed = await git(repository.rootPath, [
    "ls-tree", "-r", "--name-only", ref, "--", ...FIXED_DOCS, "spec/feature", "spec/domains",
  ]);
  const paths = listed.split("\n").map((line) => line.trim()).filter(Boolean);
  const fixed = FIXED_DOCS.filter((path) => paths.includes(path));
  const features = pickFeatureDocs(
    paths.filter((path) => /^spec\/feature\/[^/]+\.md$/.test(path)),
    date,
  );
  const domains = paths.filter((path) => /^spec\/domains\/[^/]+\.domain\.json$/.test(path))
    .sort()
    .slice(0, MAX_DOMAIN_DOCS);
  const selected = [...fixed, ...features, ...domains];
  if (selected.length === 0) return null;
  const documents = [];
  for (const path of selected) {
    const content = await git(repository.rootPath, ["show", `${ref}:${path}`]);
    if (content.trim()) documents.push({ path, content });
  }
  if (documents.length === 0) return null;
  return {
    kind: "daily",
    repository: repository.repository,
    subject: `${repository.repository} の設計資料`,
    documents: boundDocuments(documents),
  };
}

/**
 * The squashed change of a merged pull request for a merge quiz.
 *
 * @implements SPEC-SERVICE-QUIZ-MERGE
 */
export async function collectMergeMaterial({ repository, pullRequest, git = defaultGit }) {
  const sha = pullRequest.mergeCommitSha;
  const [changed, diff] = await Promise.all([
    git(repository.rootPath, ["diff", "--name-only", `${sha}^`, sha]),
    git(repository.rootPath, ["diff", "--no-color", `${sha}^`, sha]),
  ]);
  const files = changed.split("\n").map((line) => line.trim()).filter(Boolean);
  if (files.length === 0 || !diff.trim()) return null;
  return {
    kind: "merge",
    repository: repository.repository,
    subject: `#${pullRequest.number ?? pullRequest.id} ${pullRequest.title ?? ""}`.trim(),
    pullRequest: {
      title: String(pullRequest.title ?? ""),
      body: truncate(String(pullRequest.body ?? ""), 8_000),
    },
    changedFiles: files,
    documents: boundDocuments([{ path: "(diff)", content: diff }]),
  };
}

/** Paths a question may cite as evidence. */
export function evidencePaths(material) {
  if (material.kind === "merge") return material.changedFiles;
  return material.documents.map((document) => document.path);
}
