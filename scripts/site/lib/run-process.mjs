// Shared child-process helper for the Excubitor site hooks.
// No shell; stdin closed; SIGTERM / SIGINT from Excubitor are forwarded so no child is left behind.

import { spawn } from "node:child_process";

export function runProcess(command, args, { cwd, env = process.env } = {}) {
  return new Promise((resolve, reject) => {
    const child = spawn(command, args, {
      cwd,
      env,
      shell: false,
      windowsHide: true,
      stdio: ["ignore", "inherit", "inherit"],
    });
    const forward = (signal) => child.kill(signal);
    const detach = () => {
      process.off("SIGTERM", forward);
      process.off("SIGINT", forward);
    };
    process.on("SIGTERM", forward);
    process.on("SIGINT", forward);
    child.once("error", (error) => {
      detach();
      reject(error);
    });
    child.once("close", (exitCode, signal) => {
      detach();
      resolve(signal ? 1 : exitCode ?? 1);
    });
  });
}
