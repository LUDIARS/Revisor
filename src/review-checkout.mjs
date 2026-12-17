import { runProcess } from "./process.mjs";

// 審査用 worktree の展開のしかた (登録の `review_checkout`)。
//
// - `full` (既定): いままでどおり全ファイルを checkout する。
// - `sparse`: 差分のあるファイルとリポジトリ直下のファイルだけを書き出す。 残りは index にだけ
//   載せて skip-worktree にするので、 git status / diff / commit は全体を checkout したときと
//   同じに見える。 作業ツリーが大きく (数万ファイル・数十 GB)、 登録テストが作業ツリーの
//   ファイルを読まないリポジトリ向け。
//
// `git sparse-checkout` は使わない。 worktree で使うと登録元 checkout の config に
// `extensions.worktreeConfig` を書くので、 登録元リポジトリの設定を変えてしまう。
export const REVIEW_CHECKOUT_MODES = Object.freeze(["full", "sparse"]);

/**
 * 登録の `review_checkout`。 未指定は null (= full) のまま残す。
 * @implements SPEC-REVIEW-SPARSE-CHECKOUT
 */
export function validateReviewCheckout(value) {
  if (value === undefined || value === null) return null;
  if (!REVIEW_CHECKOUT_MODES.includes(value)) {
    throw new Error(`review_checkout must be one of ${REVIEW_CHECKOUT_MODES.join(", ")}.`);
  }
  return value;
}

/** 審査要求に載せる展開のしかた。 記録の無い旧登録は full。 */
export function reviewCheckoutMode(repository) {
  return repository?.reviewCheckout === "sparse" ? "sparse" : "full";
}

async function gitText(cwd, args, { configArgs = [], stdin, timeoutMs = 120_000 } = {}) {
  const result = await runProcess({ command: "git", args: [...configArgs, ...args], cwd, stdin, timeoutMs });
  if (!result.ok) {
    const name = args.find((arg) => !arg.startsWith("-")) ?? "";
    throw new Error(`git ${name} failed: ${result.stderr.trim() || result.stdout.trim()}`);
  }
  return result.stdout;
}

function nulList(output) {
  return output.split("\0").filter(Boolean);
}

/**
 * sparse で書き出すパス: merge-base から head までに差分のあるファイル (両端のどちらかに
 * あるもの) と、 head のリポジトリ直下のファイル (manifest や設定ファイル)。
 * @implements SPEC-REVIEW-SPARSE-CHECKOUT
 */
export async function sparseReviewPaths(repoPath, mergeBase, headSha) {
  const changed = nulList(await gitText(repoPath, [
    "diff", "--name-only", "--no-renames", "-z", mergeBase, headSha, "--",
  ]));
  const rootEntries = nulList(await gitText(repoPath, ["ls-tree", "-z", headSha]))
    .map((entry) => /^\d+ blob [0-9a-f]+\t(.+)$/s.exec(entry)?.[1])
    .filter(Boolean);
  return [...new Set([...changed, ...rootEntries])].sort();
}

/**
 * `sha` を指す worktree を、 `keepPaths` だけ書き出して作る。 index は全体を持ち、
 * 書き出さなかったパスは skip-worktree にする。
 * @implements SPEC-REVIEW-SPARSE-CHECKOUT
 */
export async function addSparseWorktree({ repoPath, worktreePath, sha, keepPaths, configArgs = [] }) {
  await gitText(repoPath, ["worktree", "add", "--no-checkout", "--detach", worktreePath, sha], { configArgs });
  await gitText(worktreePath, ["read-tree", sha], { configArgs });
  const keep = new Set(keepPaths);
  const indexed = nulList(await gitText(worktreePath, ["ls-files", "-z"], { configArgs }));
  const skipped = indexed.filter((path) => !keep.has(path));
  if (skipped.length > 0) {
    await gitText(worktreePath, ["update-index", "-z", "--skip-worktree", "--stdin"], {
      configArgs,
      stdin: skipped.map((path) => `${path}\0`).join(""),
    });
  }
  const present = indexed.filter((path) => keep.has(path));
  if (present.length > 0) {
    await gitText(worktreePath, ["checkout-index", "-z", "-f", "--stdin"], {
      configArgs,
      stdin: present.map((path) => `${path}\0`).join(""),
      timeoutMs: 600_000,
    });
  }
}

/**
 * `git ls-files -t -z` の出力から、 作業ツリーに書き出されていない (skip-worktree の) パスを除く。
 * sparse の審査 worktree で、 一覧のファイルを読む処理が無いファイルを開かないようにする。
 * @implements SPEC-REVIEW-SPARSE-CHECKOUT
 */
export function materializedTrackedPaths(taggedListing) {
  return nulList(taggedListing)
    .filter((entry) => !entry.startsWith("S "))
    .map((entry) => entry.slice(2));
}
