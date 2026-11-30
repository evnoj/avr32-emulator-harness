// Host-side management of the lima VM and the ttd daemon inside it.

import { execFile, spawn } from "node:child_process";
import { homedir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import { GUEST_LOG, GUEST_SOCKET, PROTOCOL_VERSION, VM_NAME, type PingResult } from "./protocol.ts";
import { RpcClient } from "./rpc.ts";

const execFileP = promisify(execFile);

export const HARNESS_DIR = resolve(dirname(fileURLToPath(import.meta.url)), "..");
export const EMU_DIR = join(HARNESS_DIR, "emu");
export const AVR32_DIR = join(HARNESS_DIR, "avr32emu");
const TEMPLATE = join(HARNESS_DIR, "lima", "avr32-harness.yaml");
const DAEMON = join(HARNESS_DIR, "src", "daemon.ts");

export interface VmStatus {
  name: string;
  status: "Running" | "Stopped" | "Broken" | "Missing" | string;
  mounts: string[];
  dir?: string;
}

export type Logger = (msg: string) => void;

async function limactl(args: string[], log?: Logger): Promise<string> {
  if (!log) {
    const { stdout } = await execFileP("limactl", args, { maxBuffer: 64 * 1024 * 1024 });
    return stdout;
  }
  // stream progress for long operations
  return new Promise((resolve, reject) => {
    const child = spawn("limactl", args, { stdio: ["ignore", "pipe", "pipe"] });
    let out = "";
    child.stdout.on("data", (d: Buffer) => (out += d.toString()));
    child.stderr.on("data", (d: Buffer) => {
      for (const line of d.toString().split("\n")) {
        const m = line.match(/msg="([^"]*)"/);
        if (m) log(m[1]);
      }
    });
    child.on("error", reject);
    child.on("close", (code) =>
      code === 0 ? resolve(out) : reject(new Error(`limactl ${args[0]} failed (exit ${code})`)),
    );
  });
}

export async function gitRoot(path: string): Promise<string> {
  const { stdout } = await execFileP("git", ["-C", path, "rev-parse", "--show-toplevel"]);
  return stdout.trim();
}

// the main checkout's root, which contains all worktrees of the repo
export async function repoRoot(path: string): Promise<string> {
  const { stdout } = await execFileP("git", ["-C", path, "rev-parse", "--path-format=absolute", "--git-common-dir"]);
  return dirname(stdout.trim());
}

const covers = (mounts: string[], dir: string) => mounts.some((m) => dir === m || dir.startsWith(m + "/"));

export async function vmStatus(): Promise<VmStatus> {
  const out = await limactl(["list", "--json"]);
  for (const line of out.split("\n")) {
    if (!line.trim()) continue;
    const inst = JSON.parse(line);
    if (inst.name === VM_NAME) {
      const mounts = (inst.config?.mounts ?? []).map((m: { location: string }) => m.location);
      return { name: VM_NAME, status: inst.status, mounts, dir: inst.dir };
    }
  }
  return { name: VM_NAME, status: "Missing", mounts: [] };
}

export function hostSocket(status?: VmStatus): string {
  return join(status?.dir ?? join(homedir(), ".lima", VM_NAME), "sock", "ttd.sock");
}

const mountsYaml = (dirs: string[]) =>
  `.mounts=[${dirs.map((d) => `{"location":${JSON.stringify(d)},"writable":true}`).join(",")}]`;

// Starts the VM, creating it or adding mounts as needed so that each of dirs
// (and the harness) is visible inside it at the same path. Adding mounts
// restarts the VM, which ends running sessions.
export async function vmUp(log?: Logger, dirs: string[] = []): Promise<VmStatus> {
  const need = [await repoRoot(HARNESS_DIR)];
  for (const d of dirs) {
    if (!covers(need, d)) need.push(await repoRoot(d).catch(() => d));
  }
  let status = await vmStatus();
  if (status.status === "Missing") {
    log?.(`creating VM ${VM_NAME} (mounting ${need.join(", ")})`);
    await limactl(["start", "--tty=false", `--name=${VM_NAME}`, "--set", mountsYaml(need), TEMPLATE], log);
  } else {
    const missing = need.filter((d) => !covers(status.mounts, d));
    if (missing.length) {
      log?.(`adding VM mounts: ${missing.join(", ")} (restarts the VM)`);
      if (status.status === "Running") await limactl(["stop", VM_NAME], log);
      await limactl(["edit", "--tty=false", "--set", mountsYaml([...status.mounts, ...missing]), VM_NAME], log);
      status = await vmStatus();
    }
    if (status.status !== "Running") {
      log?.(`starting VM ${VM_NAME}`);
      await limactl(["start", "--tty=false", VM_NAME], log);
    }
  }
  status = await vmStatus();
  if (status.status !== "Running") throw new Error(`VM ${VM_NAME} is ${status.status}`);
  return status;
}

export async function vmDown(): Promise<void> {
  const status = await vmStatus();
  if (status.status === "Running") await limactl(["stop", VM_NAME]);
}

export async function vmDestroy(): Promise<void> {
  const status = await vmStatus();
  if (status.status !== "Missing") await limactl(["delete", "--force", VM_NAME]);
}

export function vmShell(command: string): Promise<string> {
  return limactl(["shell", "--workdir", "/", VM_NAME, "--", "bash", "-c", command]);
}

async function tryPing(sock: string): Promise<{ rpc: RpcClient; ping: PingResult } | undefined> {
  try {
    const rpc = await RpcClient.connect(sock, 1000);
    try {
      let timer: NodeJS.Timeout | undefined;
      const ping = await Promise.race([
        rpc.call<PingResult>("ping"),
        new Promise<never>((_, rej) => (timer = setTimeout(() => rej(new Error("ping timeout")), 3000))),
      ]).finally(() => clearTimeout(timer));
      return { rpc, ping };
    } catch {
      rpc.close();
    }
  } catch {}
  return undefined;
}

// flock keeps a single daemon running when several clients start one at once
export async function startDaemon(): Promise<void> {
  const dir = dirname(GUEST_SOCKET);
  await vmShell(
    `mkdir -p ${dir} && setsid -f flock -n ${dir}/ttd.lock node ${DAEMON} >> ${GUEST_LOG} 2>&1 < /dev/null`,
  );
}

export async function stopDaemon(status?: VmStatus): Promise<void> {
  const found = await tryPing(hostSocket(status));
  if (!found) return;
  await found.rpc.call("shutdown").catch(() => {});
  found.rpc.close();
  await new Promise((r) => setTimeout(r, 300));
}

// Ensures the VM is running with dirs mounted and ttd is reachable.
export async function connectDaemon(log?: Logger, dirs: string[] = []): Promise<RpcClient> {
  const status = await vmUp(log, dirs);
  const sock = hostSocket(status);
  let found = await tryPing(sock);
  if (found && found.ping.protocol !== PROTOCOL_VERSION) {
    log?.(`restarting ttd (protocol ${found.ping.protocol} != ${PROTOCOL_VERSION})`);
    await found.rpc.call("shutdown").catch(() => {});
    found.rpc.close();
    found = undefined;
    await new Promise((r) => setTimeout(r, 300));
  }
  if (!found) {
    log?.("starting ttd");
    await startDaemon();
    for (let i = 0; i < 50 && !found; i++) {
      await new Promise((r) => setTimeout(r, 200));
      found = await tryPing(sock);
    }
    if (!found) throw new Error(`ttd did not come up; see ${GUEST_LOG} in the VM`);
  }
  return found.rpc;
}
