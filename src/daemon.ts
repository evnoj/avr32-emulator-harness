// ttd: the harness daemon. Runs inside the VM, builds emulators for worktrees and
// manages emulator sessions. Serves newline-delimited JSON-RPC on a unix socket
// that lima forwards to the host.

import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, rmSync, unlinkSync } from "node:fs";
import { createServer, type Socket } from "node:net";
import { cpus, homedir } from "node:os";
import { dirname, join } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";
import { EmuProcess } from "./emu-process.ts";
import {
  GUEST_SOCKET,
  PROTOCOL_VERSION,
  type BuildParams,
  type BuildResult,
  type PingResult,
  type ProfileFunction,
  type ProfileReport,
  type RpcRequest,
  type RpcResponse,
  type SessionCreateParams,
  type SessionExecParams,
  type SessionInfo,
} from "./protocol.ts";

const IDLE_TIMEOUT_MS = Number(process.env.TTD_IDLE_TIMEOUT_MS ?? 2 * 60 * 60 * 1000);
const BUILD_ROOT = join(homedir(), ".cache", "tt-harness", "build");

class RpcError extends Error {
  output?: string;
  constructor(message: string, output?: string) {
    super(message);
    this.output = output;
  }
}

interface Session {
  info: SessionInfo;
  emu: EmuProcess;
  queue: Promise<unknown>;
  profileFile?: string;
}

// callgrind --toggle-collect flips collection on entry and back on exit, with
// collection initially off. Firmware entry points turn it on; mock hardware
// called from firmware turns it off again. Toggled functions must not nest
// other than entry point -> mock.
const PROFILE_ENTRY_POINTS = ["initialize_module", "process_timers", "drain_events"];
const PROFILE_MOCKS = [
  "screen_draw_region",
  "screen_clear",
  "spi_write",
  "spi_selectChip",
  "spi_unselectChip",
  "gpio_set_*",
  "gpio_clr_*",
  "gpio_get_pin_value",
  "adc_convert",
  "i2c_leader_*",
  "flashc_*",
];

const sessions = new Map<string, Session>();
const builds = new Map<string, Promise<BuildResult>>();
let nextSessionId = 1;

function buildDirFor(worktree: string, emuWorktree = worktree, profile = false): string {
  const key = `${worktree}\0${emuWorktree}${profile ? "\0profile" : ""}`;
  const hash = createHash("sha256").update(key).digest("hex").slice(0, 12);
  return join(BUILD_ROOT, hash);
}

function run(cmd: string, args: string[]): Promise<{ code: number; output: string }> {
  return new Promise((resolve) => {
    const child = spawn(cmd, args, { stdio: ["ignore", "pipe", "pipe"] });
    let output = "";
    child.stdout.on("data", (d: Buffer) => (output += d.toString()));
    child.stderr.on("data", (d: Buffer) => (output += d.toString()));
    child.on("close", (code) => resolve({ code: code ?? -1, output }));
    child.on("error", (e) => resolve({ code: -1, output: String(e) }));
  });
}

async function doBuild({ worktree, emuWorktree, clean, profile }: BuildParams): Promise<BuildResult> {
  const emuDir = join(emuWorktree ?? worktree, "harness", "emu");
  if (!existsSync(join(emuDir, "Makefile")))
    throw new RpcError(`${emuDir}/Makefile not found (is the worktree mounted in the VM?)`);
  if (!existsSync(join(worktree, "libavr32", "src")))
    throw new RpcError(`${worktree}/libavr32 is empty; run git submodule update --init`);
  const buildDir = buildDirFor(worktree, emuWorktree, profile);
  if (clean) rmSync(buildDir, { recursive: true, force: true });
  const { code, output } = await run("make", [
    "-C",
    emuDir,
    `REPO=${worktree}`,
    `BUILD_DIR=${buildDir}`,
    `-j${cpus().length}`,
    "-s",
    ...(profile ? ["GIT_VERSION=profile"] : []),
  ]);
  if (code !== 0) throw new RpcError(`build failed (exit ${code})`, output.slice(-20000));
  return { binary: join(buildDir, "tt-emu"), buildDir, output };
}

function build(params: BuildParams): Promise<BuildResult> {
  // serialize builds of the same worktree
  const key = buildDirFor(params.worktree, params.emuWorktree, params.profile);
  const prev = builds.get(key) ?? Promise.resolve();
  const next = prev.catch(() => {}).then(() => doBuild(params));
  builds.set(key, next);
  return next;
}

function getSession(id: string): Session {
  const s = sessions.get(id);
  if (!s) throw new RpcError(`no such session: ${id}`);
  return s;
}

async function exec(s: Session, commands: string[]) {
  s.info.lastUsedAt = new Date().toISOString();
  const run = s.queue.catch(() => {}).then(() => s.emu.exec(commands));
  s.queue = run;
  return run;
}

function hex(text: string): string {
  return Buffer.from(text, "utf8").toString("hex");
}

async function createSession(p: SessionCreateParams): Promise<SessionInfo> {
  const binary =
    p.build === false
      ? join(buildDirFor(p.worktree, p.emuWorktree, p.profile), "tt-emu")
      : (await build({ worktree: p.worktree, emuWorktree: p.emuWorktree, profile: p.profile })).binary;
  if (!existsSync(binary)) throw new RpcError(`emulator not built: ${binary}`);
  const id = `s${nextSessionId++}`;
  let emu: EmuProcess;
  let profileFile: string | undefined;
  if (p.profile) {
    profileFile = join(dirname(binary), `callgrind.${id}.${process.pid}.out`);
    emu = new EmuProcess("valgrind", [
      "--tool=callgrind",
      "--separate-recs=1",
      `--callgrind-out-file=${profileFile}`,
      ...[...PROFILE_ENTRY_POINTS, ...PROFILE_MOCKS].map((f) => `--toggle-collect=${f}`),
      binary,
    ]);
  } else emu = new EmuProcess(binary);
  const now = new Date().toISOString();
  const s: Session = {
    info: { id, worktree: p.worktree, binary, pid: emu.pid, createdAt: now, lastUsedAt: now },
    emu,
    queue: Promise.resolve(),
    profileFile,
  };
  emu.child.on("exit", () => sessions.delete(id));

  const commands: string[] = [];
  if (p.nvram) commands.push(`nvram_load ${p.nvram}`);
  for (const [slot, text] of Object.entries(p.scenes ?? {})) commands.push(`scene_load ${slot} ${hex(text)}`);
  if (p.sceneSelect !== undefined) commands.push(`scene_select ${p.sceneSelect}`);
  if (p.boot !== false) commands.push("boot");
  try {
    const results = await exec(s, commands);
    const failed = results.find((r) => !r.ok);
    if (failed) throw new RpcError(`session setup failed: ${failed.error}`);
  } catch (e) {
    emu.kill();
    throw e;
  }
  sessions.set(id, s);
  return s.info;
}

async function annotate(file: string, inclusive: boolean): Promise<Map<string, number>> {
  const { code, output } = await run("callgrind_annotate", [
    `--inclusive=${inclusive ? "yes" : "no"}`,
    "--threshold=100",
    "--auto=no",
    file,
  ]);
  if (code !== 0) throw new RpcError("callgrind_annotate failed", output);
  const costs = new Map<string, number>();
  for (const line of output.split("\n")) {
    const m = line.match(/^\s*([\d,]+)\s+(?:\([\s\d.]+%\)\s+)?(\S.*?):([^:\s]+)(?:\s+\[.*\])?$/);
    if (m) costs.set(`${m[2]}:${m[3]}`, Number(m[1].replaceAll(",", "")));
  }
  return costs;
}

async function finishProfile(s: Session): Promise<ProfileReport> {
  if (!s.profileFile) throw new RpcError(`session ${s.info.id} is not profiling`);
  await exec(s, ["quit"]).catch(() => {});
  await s.emu.exited;
  sessions.delete(s.info.id);
  const [incl, self] = await Promise.all([annotate(s.profileFile, true), annotate(s.profileFile, false)]);
  rmSync(s.profileFile, { force: true });

  const root = s.info.worktree + "/";
  const functions: ProfileFunction[] = [];
  for (const [key, inclusive] of incl) {
    const i = key.lastIndexOf(":");
    const file = key.slice(0, i);
    if (!file.startsWith(root) || file.startsWith(root + "harness/")) continue;
    functions.push({ file: file.slice(root.length), name: key.slice(i + 1), inclusive, self: self.get(key) ?? 0 });
  }
  functions.sort((a, b) => b.inclusive - a.inclusive);
  const cost = (name: string) => functions.find((f) => f.name === name)?.inclusive ?? 0;
  const emuCost = (name: string) => {
    for (const [key, v] of incl) if (key.endsWith(`harness/emu/main.c:${name}`)) return v;
    return 0;
  };
  const boot = cost("initialize_module");
  const interrupts = cost("process_timers");
  const events = emuCost("drain_events");
  return { boot, interrupts, events, total: boot + interrupts + events, functions };
}

async function handle(method: string, params: any): Promise<unknown> {
  switch (method) {
    case "ping":
      return {
        protocol: PROTOCOL_VERSION,
        pid: process.pid,
        source: dirname(fileURLToPath(import.meta.url)),
      } satisfies PingResult;
    case "build":
      return build(params as BuildParams);
    case "session.create":
      return createSession(params as SessionCreateParams);
    case "session.list":
      return [...sessions.values()].map((s) => s.info);
    case "session.exec": {
      const { id, commands } = params as SessionExecParams;
      return { results: await exec(getSession(id), commands) };
    }
    case "session.profile":
      return finishProfile(getSession(params.id));
    case "session.close": {
      const s = getSession(params.id);
      s.emu.kill();
      sessions.delete(params.id);
      return {};
    }
    case "session.closeAll":
      for (const s of sessions.values()) s.emu.kill();
      sessions.clear();
      return {};
    case "shutdown":
      setTimeout(() => shutdown(), 50);
      return {};
    default:
      throw new RpcError(`unknown method: ${method}`);
  }
}

function serve(sock: Socket) {
  const lines = createInterface({ input: sock });
  lines.on("error", () => {});
  lines.on("line", async (line) => {
    let req: RpcRequest;
    try {
      req = JSON.parse(line);
    } catch {
      return;
    }
    let res: RpcResponse;
    try {
      res = { id: req.id, result: await handle(req.method, req.params) };
    } catch (e) {
      const err = e as RpcError;
      res = { id: req.id, error: { message: err.message, output: err.output } };
    }
    if (!sock.destroyed) sock.write(JSON.stringify(res) + "\n");
  });
  sock.on("error", () => {});
}

function shutdown() {
  for (const s of sessions.values()) s.emu.kill();
  try {
    unlinkSync(GUEST_SOCKET);
  } catch {}
  process.exit(0);
}

mkdirSync(dirname(GUEST_SOCKET), { recursive: true });
try {
  unlinkSync(GUEST_SOCKET);
} catch {}
const server = createServer(serve);
server.listen(GUEST_SOCKET, () => console.log(`ttd ${process.pid} listening on ${GUEST_SOCKET}`));

setInterval(() => {
  const cutoff = Date.now() - IDLE_TIMEOUT_MS;
  for (const [id, s] of sessions) {
    if (Date.parse(s.info.lastUsedAt) < cutoff) {
      console.log(`closing idle session ${id}`);
      s.emu.kill();
      sessions.delete(id);
    }
  }
}, 60_000).unref();

process.on("SIGTERM", shutdown);
process.on("SIGINT", shutdown);
