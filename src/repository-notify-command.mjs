import { option } from "./local-pr-commands.mjs";
import { createRevisorApiClient } from "./revisor-api-client.mjs";

// 登録リポジトリの通知先の変更はサーバの API で行う (spec/feature/db-access-boundary.md)。
// 変更系なので、ほかの CLI と同じく workflow token を付けて送る。
export async function runRepositoryNotifyCommand(args, {
  env = process.env,
  stdout = process.stdout,
  createApi = () => createRevisorApiClient({ env }),
} = {}) {
  if (args[0] !== "repo" || args[1] !== "notify") return null;
  const repository = args[2];
  const release = option(args, "--release");
  if (!repository || !release) throw new Error("repo notify requires <owner/name> and --release <json-array>.");
  const notify = { release: JSON.parse(release) };
  const merged = option(args, "--merged");
  if (merged) notify.merged = JSON.parse(merged);
  const body = await createApi().patch(
    `/v1/repositories/${encodeURIComponent(repository)}/notify`,
    { notify },
  );
  stdout.write(args.includes("--json") ? `${JSON.stringify(body.repository, null, 2)}\n` : `Updated notifications for ${body.repository.repository}.\n`);
  return 0;
}
