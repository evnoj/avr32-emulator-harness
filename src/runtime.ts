// Host-side management of the harness container.
//
// There is one container per pair of harness image and artifact directory, so
// every checkout (and every harness version) gets its own daemon. The image
// id comes from the file harness.mk writes into the artifact directory; the
// container's name is derived from both, which is how any client (a test, the
// CLI, a script) finds the daemon that belongs to its artifacts.

import { execFile } from "node:child_process";
import { createHash, randomBytes } from "node:crypto";
import { existsSync, readFileSync, statSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import { DAEMON_PORT, PROTOCOL_VERSION, type HelloResult } from "./protocol.ts";
import { RpcClient } from "./rpc.ts";

const execFileP = promisify(execFile);

export const HARNESS_DIR = resolve(dirname(fileURLToPath(import.meta.url)), "..");
export const DEFAULT_ARTIFACTS = "build/harness";
const TOKEN_LABEL = "avr32-harness.token";
const ARTIFACTS_LABEL = "avr32-harness.artifacts";

export type Logger = (msg: string) => void;

// the docker-compatible CLI used to run containers
export const containerTool = (): string => process.env.CONTAINER_TOOL || "docker";

export const artifactsDir = (dir?: string): string => resolve(dir ?? process.env.AVR32_HARNESS_ARTIFACTS ?? DEFAULT_ARTIFACTS);

async function tool(args: string[]): Promise<{ ok: boolean; stdout: string; stderr: string }> {
  try {
    const { stdout, stderr } = await execFileP(containerTool(), args, { maxBuffer: 16 * 1024 * 1024 });
    return { ok: true, stdout, stderr };
  } catch (e: any) {
    if (e.code === "ENOENT")
      throw new Error(`container tool "${containerTool()}" not found; set CONTAINER_TOOL (docker, podman, nerdctl)`);
    return { ok: false, stdout: e.stdout ?? "", stderr: e.stderr ?? String(e) };
  }
}

export interface ContainerRef {
  artifacts: string;
  image: string;
  name: string;
}

// Which container serves an artifact directory.
export function containerRef(dir?: string): ContainerRef {
  const artifacts = artifactsDir(dir);
  if (!existsSync(artifacts) || !statSync(artifacts).isDirectory())
    throw new Error(`artifact directory ${artifacts} doesn't exist; build the artifacts first (see the harness README)`);
  const imageFile = join(artifacts, ".image");
  if (!existsSync(imageFile))
    throw new Error(`${imageFile} not found; build the harness image first (make harness-image)`);
  const image = readFileSync(imageFile, "utf8").trim();
  const hash = createHash("sha256").update(`${image}\0${artifacts}`).digest("hex").slice(0, 12);
  return { artifacts, image, name: `avr32-harness-${hash}` };
}

interface Running {
  port: number;
  token: string;
}

async function inspect(name: string): Promise<Running | "stopped" | undefined> {
  const r = await tool(["inspect", "--type", "container", "--format", `{{.State.Running}} {{index .Config.Labels "${TOKEN_LABEL}"}}`, name]);
  if (!r.ok) return undefined;
  const [running, token] = r.stdout.trim().split(" ");
  if (running !== "true") return "stopped";
  const p = await tool(["port", name, `${DAEMON_PORT}/tcp`]);
  // "127.0.0.1:49153"; some tools print one line per address family
  const m = p.ok ? p.stdout.split("\n")[0].match(/:(\d+)\s*$/) : null;
  if (!m) return undefined;
  return { port: Number(m[1]), token };
}

async function start(ref: ContainerRef, log?: Logger): Promise<void> {
  // a container left from an older image for these artifacts (the harness was
  // rebuilt) would only idle: replace it
  const stale = await tool(["ps", "--all", "--quiet", "--filter", `label=${ARTIFACTS_LABEL}=${ref.artifacts}`]);
  for (const id of stale.ok ? stale.stdout.split("\n").filter(Boolean) : []) await tool(["rm", "--force", id]);
  const token = randomBytes(16).toString("hex");
  log?.(`starting harness container ${ref.name}`);
  const r = await tool([
    "run",
    "--detach",
    "--rm",
    "--name",
    ref.name,
    "--label",
    `${TOKEN_LABEL}=${token}`,
    "--label",
    `${ARTIFACTS_LABEL}=${ref.artifacts}`,
    "--env",
    `HARNESS_TOKEN=${token}`,
    // loopback only, on a host port the runtime picks
    "--publish",
    `127.0.0.1::${DAEMON_PORT}`,
    "--volume",
    `${ref.artifacts}:/artifacts:ro`,
    ref.image,
    "daemon",
  ]);
  // another client may have started it first; the caller looks it up again
  if (!r.ok && !/already|in use|exists/i.test(r.stderr)) throw new Error(`could not start the harness container: ${r.stderr.trim()}`);
}

async function hello(port: number, token: string): Promise<RpcClient | undefined> {
  let rpc: RpcClient | undefined;
  try {
    rpc = await RpcClient.connect(port, "127.0.0.1", 1000);
    const res = await rpc.call<HelloResult>("hello", { token, protocol: PROTOCOL_VERSION });
    if (res.protocol !== PROTOCOL_VERSION)
      throw new Error(`the harness container speaks protocol ${res.protocol}, this client ${PROTOCOL_VERSION}; rebuild the image`);
    return rpc;
  } catch (e) {
    rpc?.close();
    if (e instanceof Error && /speaks protocol/.test(e.message)) throw e;
    return undefined;
  }
}

// Connects to the daemon for an artifact directory, starting its container if
// it isn't running.
export async function connectDaemon(dir?: string, log?: Logger): Promise<RpcClient> {
  const ref = containerRef(dir);
  // the published port can take a moment to become reachable from the host
  const deadline = Date.now() + 30_000;
  let startedAt = 0;
  for (;;) {
    const state = await inspect(ref.name);
    if (typeof state === "object") {
      const rpc = await hello(state.port, state.token);
      if (rpc) return rpc;
    } else {
      if (state === "stopped") await tool(["rm", "--force", ref.name]);
      if (!startedAt) {
        await start(ref, log);
        startedAt = Date.now();
      } else if (Date.now() - startedAt > 5000) {
        throw new Error(
          `the harness container ${ref.name} exited right after starting; to see why: ${containerTool()} run --rm ${ref.image} daemon`,
        );
      }
    }
    if (Date.now() > deadline) throw new Error(`the harness daemon in container ${ref.name} did not become reachable`);
    await new Promise((r) => setTimeout(r, 200));
  }
}

// Stops the container for an artifact directory, ending its instances.
export async function containerDown(dir?: string): Promise<boolean> {
  const ref = containerRef(dir);
  const state = await inspect(ref.name);
  if (!state) return false;
  await tool(["rm", "--force", ref.name]);
  return true;
}

export async function containerLogs(dir?: string, tail = 200): Promise<string> {
  const ref = containerRef(dir);
  const r = await tool(["logs", "--tail", String(tail), ref.name]);
  return r.ok ? r.stdout + r.stderr : `no container for ${ref.artifacts}`;
}

export async function containerStatus(dir?: string): Promise<{ name: string; image: string; artifacts: string; running: boolean; port?: number }> {
  const ref = containerRef(dir);
  const state = await inspect(ref.name);
  const running = typeof state === "object";
  return { ...ref, running, port: running ? state.port : undefined };
}
