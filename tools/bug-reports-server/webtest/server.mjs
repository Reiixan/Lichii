// Starts the real server on free ports with an empty data folder and fills it with seed.py.
import { execFile, spawn } from "node:child_process";
import { mkdtemp, rm } from "node:fs/promises";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";

const here = dirname(fileURLToPath(import.meta.url));
const run = promisify(execFile);

const freePort = () => new Promise((resolve) => {
  const probe = createServer().listen(0, "127.0.0.1", () => {
    const { port } = probe.address();
    probe.close(() => resolve(port));
  });
});

export async function startServer({ seed = true, hostile = false, env = {} } = {}) {
  const folder = await mkdtemp(join(tmpdir(), "bug-reports-"));
  const binary = join(folder, "server");
  await run("go", ["build", "-o", binary, "."], { cwd: dirname(here) });
  const [uploads, dashboard] = [await freePort(), await freePort()].map((port) => `127.0.0.1:${port}`);
  const data = join(folder, "data");
  const child = spawn(binary, { stdio: "ignore", env: { ...process.env, BUGREPORTS_LOCAL_LOGIN: "1", BUGREPORTS_MIN_FREE_GIB: "1",
    BUGREPORTS_DATA_DIR: data, BUGREPORTS_UPLOAD_ADDR: uploads, BUGREPORTS_DASHBOARD_ADDR: dashboard, ...env } });
  const url = `http://${dashboard}`;
  for (let i = 0; ; i++) {
    if (await fetch(`${url}/healthz`).then((r) => r.ok, () => false)) break;
    if (i > 100 || child.exitCode !== null) throw new Error("the server didn't start");
    await new Promise((resolve) => setTimeout(resolve, 100));
  }
  const stop = async () => {
    const ended = new Promise((resolve) => child.once("exit", resolve));
    child.kill();
    await ended;
    await rm(folder, { recursive: true, force: true });
  };
  let sample = null;
  if (seed) {
    const args = ["-I", join(here, "seed.py"), "--uploads", `http://${uploads}`, "--dashboard", url, "--data", data, ...(hostile ? ["--hostile"] : [])];
    try {
      sample = JSON.parse((await run("python3", args, { maxBuffer: 1 << 24 })).stdout);
    } catch (error) {
      await stop();
      throw error;
    }
  }
  return { url, sample, stop };
}
