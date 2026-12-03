import { spawn } from "node:child_process";
import { spawnOneShot } from "@ludiars/one-shot";
import { isGitCommand, managedGitInvocation } from "./git-runtime.mjs";

export async function runProcess({
  command,
  args,
  cwd,
  stdin = "",
  timeoutMs = 10 * 60_000,
  env = process.env,
  oneShot = false,
}) {
  return new Promise((resolve) => {
    let stdout = "";
    let stderr = "";
    let settled = false;
    let stdinFailed = false;
    let invocation = { command, args, env };
    try {
      if (isGitCommand(command)) invocation = managedGitInvocation(args, { cwd, env });
    } catch (error) {
      resolve({ ok: false, stdout, stderr: error.message, exitCode: null });
      return;
    }
    // 渡す入力が無いコマンド (git merge-base 等) には入力の口を開かない。開いて空文字を
    // 書くと、すぐ終わる子が先に口を閉じたとき EPIPE になり、成功 (exit 0) が失敗扱いになる。
    const hasInput = stdin !== undefined && stdin !== null && stdin !== "";
    let child;
    try {
      child = (oneShot ? spawnOneShot : spawn)(invocation.command, invocation.args, {
        cwd,
        env: invocation.env,
        windowsHide: true,
        shell: false,
        stdio: [hasInput ? "pipe" : "ignore", "pipe", "pipe"],
      });
    } catch (error) {
      resolve({ ok: false, stdout, stderr: error.message, exitCode: null });
      return;
    }
    const finish = (result) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      resolve(result);
    };
    const timer = setTimeout(() => {
      try {
        child.kill("SIGKILL");
      } catch {
        // The process may already be exiting; timeout remains the reported result.
      }
      finish({
        ok: false,
        stdout,
        stderr: `${stderr}\nprocess timed out`,
        exitCode: null,
        timedOut: true,
      });
    }, timeoutMs);
    child.stdout.on("data", (chunk) => {
      stdout += chunk.toString("utf8");
    });
    child.stderr.on("data", (chunk) => {
      stderr += chunk.toString("utf8");
    });
    child.on("error", (error) => {
      finish({ ok: false, stdout, stderr: error.message, exitCode: null });
    });
    child.on("close", (exitCode) => {
      finish({ ok: exitCode === 0 && !stdinFailed, stdout, stderr, exitCode });
    });
    if (!hasInput) return;
    child.stdin.on("error", (error) => {
      // A child can close its input while end() is still writing. Stream errors
      // do not reach child.on('error'); without this handler they kill the worker.
      // Await close (or timeout) so the child is reaped and its diagnostics retained.
      stdinFailed = true;
      stderr += `\nstdin write failed (${error.code ?? "unknown"})`;
    });
    child.stdin.end(stdin, "utf8");
  });
}

// `env` is optional and defaults to the service environment: a caller that only
// needs to add one variable must not have to reconstruct PATH (and ComSpec on
// Windows), because a CLI launched without them cannot be found at all.
export async function runNamedCli({ name, args, cwd, stdin, timeoutMs, env = process.env }) {
  if ((name === "claude" && (args.includes("-p") || args.includes("--print"))) ||
      (name === "codex" && args.includes("exec"))) {
    return runProcess({ command: name, args, cwd, stdin, timeoutMs, env, oneShot: true });
  }
  if (process.platform === "win32") {
    // npm-installed CLIs are .cmd shims on Windows. cmd.exe is required to
    // launch them; the command name and arguments are Revisor-owned constants.
    return runProcess({
      command: process.env.ComSpec ?? "cmd.exe",
      args: ["/d", "/s", "/c", name, ...args],
      cwd,
      stdin,
      timeoutMs,
      env,
    });
  }
  return runProcess({
    command: name,
    args,
    cwd,
    stdin,
    timeoutMs,
    env,
  });
}
