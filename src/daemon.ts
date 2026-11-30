// ttd: the harness daemon. Runs inside the VM, builds emulators for worktrees and
// manages emulator sessions. Serves newline-delimited JSON-RPC on a unix socket
// that lima forwards to the host.
//
// Sessions can be linked into a rack: their emulators share an i2c bus and a
// clock. Whichever member advances time drives the others in lockstep, one
// millisecond at a time, and i2c transfers to another member's follower
// address are delivered to it synchronously.

import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readdirSync, rmSync, unlinkSync } from "node:fs";
import { createServer, type Socket } from "node:net";
import { cpus, homedir, tmpdir } from "node:os";
import { basename, dirname, join } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";
import { EmuProcess } from "./emu-process.ts";
import {
  FIRMWARE_ELF,
  GUEST_SOCKET,
  PROTOCOL_VERSION,
  type BuildParams,
  type BuildResult,
  type EmuResponse,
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
const BUILD_ROOT = join(homedir(), ".cache", "avr32-harness", "build");

class RpcError extends Error {
  output?: string;
  constructor(message: string, output?: string) {
    super(message);
    this.output = output;
  }
}

interface Queue {
  queue: Promise<unknown>;
}

interface Session extends Queue {
  info: SessionInfo;
  emu: EmuProcess;
  profileFile?: string;
  followerAddr: number;
  rack?: Rack;
}

interface Rack extends Queue {
  id: string;
  members: Session[];
}

const sessions = new Map<string, Session>();
const builds = new Map<string, Promise<BuildResult>>();
let nextSessionId = 1;
let nextRackId = 1;

////////////////////////////////////////////////////////////////////////////////
// builds

function buildDirFor({ worktree, module, emuDir, profile, backend }: BuildParams): string {
  const key = [worktree, module, emuDir, profile ? "profile" : "", backend === "avr32" ? "avr32" : ""].join("\0");
  return join(BUILD_ROOT, createHash("sha256").update(key).digest("hex").slice(0, 12));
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

// the firmware's own ELF, which the avr32 backend runs
function firmwareElf(p: BuildParams): string {
  const elf = join(p.worktree, FIRMWARE_ELF[p.module]);
  if (!existsSync(elf))
    throw new RpcError(
      `${elf} not found; the avr32 backend runs the firmware's own build. Build it first: avr32-harness firmware`,
    );
  return elf;
}

async function buildAvr32(p: BuildParams): Promise<BuildResult> {
  if (!p.avr32Dir || !existsSync(join(p.avr32Dir, "Makefile")))
    throw new RpcError(`${p.avr32Dir}/Makefile not found (is the harness mounted in the VM?)`);
  if (p.profile) throw new RpcError("profiling (callgrind) is only supported by the native backend");
  firmwareElf(p);
  const buildDir = buildDirFor(p);
  if (p.clean) rmSync(buildDir, { recursive: true, force: true });
  const { code, output } = await run("make", ["-C", p.avr32Dir, `BUILD=${buildDir}`, `-j${cpus().length}`, "-s"]);
  if (code !== 0) throw new RpcError(`avr32emu build failed (exit ${code})`, output.slice(-20000));
  return { binary: join(buildDir, "avr32emu"), buildDir, output };
}

async function doBuild(p: BuildParams): Promise<BuildResult> {
  if (p.backend === "avr32") return buildAvr32(p);
  if (!existsSync(join(p.emuDir, "Makefile")))
    throw new RpcError(`${p.emuDir}/Makefile not found (is the harness mounted in the VM?)`);
  if (!existsSync(join(p.worktree, "libavr32", "src")))
    throw new RpcError(`${p.worktree}/libavr32 is empty; run git submodule update --init`);
  const buildDir = buildDirFor(p);
  if (p.clean) rmSync(buildDir, { recursive: true, force: true });
  const { code, output } = await run("make", [
    "-C",
    p.emuDir,
    `MODULE=${p.module}`,
    `REPO=${p.worktree}`,
    `BUILD_DIR=${buildDir}`,
    `-j${cpus().length}`,
    "-s",
    ...(p.profile ? ["GIT_VERSION=profile"] : []),
  ]);
  if (code !== 0) throw new RpcError(`build failed (exit ${code})`, output.slice(-20000));
  return { binary: join(buildDir, "emu"), buildDir, output };
}

function build(p: BuildParams): Promise<BuildResult> {
  // serialize builds of the same build dir
  const key = buildDirFor(p);
  const prev = builds.get(key) ?? Promise.resolve();
  const next = prev.catch(() => {}).then(() => doBuild(p));
  builds.set(key, next);
  return next;
}

////////////////////////////////////////////////////////////////////////////////
// sessions and racks

function getSession(id: string): Session {
  const s = sessions.get(id);
  if (!s) throw new RpcError(`no such session: ${id}`);
  return s;
}

// commands for any member of a rack are serialized on the rack
function enqueue<T>(s: Session, fn: () => Promise<T>): Promise<T> {
  s.info.lastUsedAt = new Date().toISOString();
  const q: Queue = s.rack ?? s;
  const run = q.queue.catch(() => {}).then(fn);
  q.queue = run;
  return run;
}

function exec(s: Session, commands: string[]): Promise<EmuResponse[]> {
  return enqueue(s, () => s.emu.exec(commands));
}

async function execOk(emu: EmuProcess, commands: string[]): Promise<EmuResponse[]> {
  const results = await emu.exec(commands);
  const failed = results.findIndex((r) => !r.ok);
  if (failed >= 0) throw new RpcError(`${commands[failed].split(" ")[0]}: ${results[failed].error}`);
  return results;
}

function hex(text: string): string {
  return Buffer.from(text, "utf8").toString("hex");
}

// callgrind --toggle-collect flips collection on entering and leaving a
// function. The emulator turns collection on while firmware code runs; mock
// hardware called from firmware turns it off again.
const PROFILE_MOCKS = [
  "screen_draw_region",
  "screen_clear",
  "spi_write",
  "spi_selectChip",
  "spi_unselectChip",
  "gpio_set_*",
  "gpio_clr_*",
  "gpio_tgl_*",
  "gpio_get_pin_value",
  "adc_convert",
  "i2c_leader_*",
  "flashc_*",
  "ftdi_*",
  "emu_delay_*",
];

// the emulator command line for a session: the avr32 emulator takes the module
// and the firmware ELF
function emuArgs(p: BuildParams): string[] {
  return p.backend === "avr32" ? ["-s", p.module, firmwareElf(p)] : [];
}

function spawnEmu(binary: string, p: BuildParams, profileFile?: string): EmuProcess {
  if (!profileFile) return new EmuProcess(binary, emuArgs(p));
  if (p.backend === "avr32") throw new RpcError("profiling (callgrind) is only supported by the native backend");
  return new EmuProcess("valgrind", [
    "--tool=callgrind",
    "--separate-recs=1",
    `--callgrind-out-file=${profileFile}`,
    ...PROFILE_MOCKS.map((f) => `--toggle-collect=${f}`),
    binary,
  ]);
}

// Loads an ansible preset into flash by booting once and saving nvram, as the
// firmware's preset loading (USB disk mode) only works on initialized flash.
async function prepareNvram(binary: string, p: SessionCreateParams): Promise<string | undefined> {
  if (!p.preset) return p.nvram;
  if (p.module !== "ansible") throw new RpcError("preset is only supported for ansible");
  const file = join(tmpdir(), `avr32-harness-${process.pid}-${nextSessionId}.nvram`);
  const emu = new EmuProcess(binary, emuArgs(p));
  try {
    await execOk(emu, [
      ...(p.nvram ? [`nvram_load ${p.nvram}`] : []),
      "boot",
      `preset_load ${hex(p.preset)}`,
      `nvram_save ${file}`,
    ]);
  } finally {
    emu.kill();
  }
  return file;
}

async function createSession(p: SessionCreateParams): Promise<SessionInfo> {
  const binary =
    p.build === false ? join(buildDirFor(p), p.backend === "avr32" ? "avr32emu" : "emu") : (await build(p)).binary;
  if (!existsSync(binary)) throw new RpcError(`emulator not built: ${binary}`);
  const linkTo = p.link ? getSession(p.link) : undefined;
  const nvram = await prepareNvram(binary, p);

  const id = `s${nextSessionId++}`;
  const profileFile = p.profile ? join(dirname(binary), `callgrind.${id}.${process.pid}.out`) : undefined;
  const emu = spawnEmu(binary, p, profileFile);
  const now = new Date().toISOString();
  const s: Session = {
    info: {
      id,
      module: p.module,
      backend: p.backend ?? "native",
      worktree: p.worktree,
      binary,
      pid: emu.pid,
      createdAt: now,
      lastUsedAt: now,
    },
    emu,
    queue: Promise.resolve(),
    profileFile,
    followerAddr: -1,
  };
  emu.onFollowerAddr = (addr) => (s.followerAddr = addr);
  emu.child.on("exit", () => {
    sessions.delete(id);
    if (s.rack) s.rack.members = s.rack.members.filter((m) => m !== s);
    if (p.preset && nvram) rmSync(nvram, { force: true });
  });

  const commands = [...(nvram ? [`nvram_load ${nvram}`] : []), ...(p.setup ?? [])];
  if (p.boot !== false) commands.push("boot");
  try {
    await execOk(emu, commands);
    if (linkTo) await joinRack(s, linkTo);
  } catch (e) {
    emu.kill();
    throw e;
  }
  sessions.set(id, s);
  return s.info;
}

async function stateTime(emu: EmuProcess): Promise<number> {
  const [r] = await execOk(emu, ["state"]);
  return r.t as number;
}

// Links s into other's rack: aligns their clocks, then turns on the bus.
async function joinRack(s: Session, other: Session) {
  let rack = other.rack;
  if (!rack) {
    rack = { id: `r${nextRackId++}`, members: [other], queue: Promise.resolve() };
    await enqueue(other, () => addToRack(rack!, other));
  }
  await enqueue(other, async () => {
    const [ts, tr] = [await stateTime(s.emu), await stateTime(other.emu)];
    if (ts < tr) await execOk(s.emu, [`follow ${tr - ts}`]);
    else if (tr < ts) for (const m of rack!.members) await execOk(m.emu, [`follow ${ts - tr}`]);
    await addToRack(rack!, s);
  });
}

async function addToRack(rack: Rack, s: Session) {
  s.rack = rack;
  s.info.rack = rack.id;
  rack.members.push(s);
  s.emu.busHandler = (req) => serveBus(s, req);
  await execOk(s.emu, ["bus 1"]);
}

// a bus request from rack member s
async function serveBus(s: Session, req: string): Promise<string> {
  const rack = s.rack;
  const others = rack ? rack.members.filter((m) => m !== s && m.emu.alive) : [];
  if (req === "tick") {
    for (const m of others) await execOk(m.emu, ["follow 1"]);
    return "ok";
  }
  let m = req.match(/^tx (\d+) ([0-9a-f]*)$/);
  if (m) {
    const target = others.find((o) => o.followerAddr === Number(m![1]));
    if (!target) return "handled 0";
    if (target.emu.busWaiting) return target.emu.busRequest(`write ${m[1]} ${m[2]}`);
    const [r] = await target.emu.exec([`ii_write ${m[1]} ${m[2]}`]);
    return `handled ${r.handled ? 1 : 0}`;
  }
  m = req.match(/^rx (\d+) (\d+)$/);
  if (m) {
    const target = others.find((o) => o.followerAddr === Number(m![1]));
    if (!target) return "handled 0";
    if (target.emu.busWaiting) return target.emu.busRequest(`read ${m[1]} ${m[2]}`);
    const [r] = await target.emu.exec([`ii_read ${m[1]} ${m[2]}`]);
    return `handled ${r.handled ? 1 : 0} ${r.data ?? ""}`;
  }
  return "error";
}

function closeSession(s: Session) {
  s.emu.kill();
  sessions.delete(s.info.id);
}

////////////////////////////////////////////////////////////////////////////////
// profiles

async function annotate(file: string, inclusive: boolean): Promise<{ total: number; costs: Map<string, number> }> {
  const { code, output } = await run("callgrind_annotate", [
    `--inclusive=${inclusive ? "yes" : "no"}`,
    "--threshold=100",
    "--auto=no",
    file,
  ]);
  if (code !== 0) throw new RpcError("callgrind_annotate failed", output);
  const costs = new Map<string, number>();
  let total = 0;
  for (const line of output.split("\n")) {
    const t = line.match(/^\s*([\d,]+)\s+(?:\([\s\d.]+%\)\s+)?PROGRAM TOTALS/);
    if (t) total = Number(t[1].replaceAll(",", ""));
    const m = line.match(/^\s*([\d,]+)\s+(?:\([\s\d.]+%\)\s+)?(\S.*?):([^:\s]+)(?:\s+\[.*\])?$/);
    if (m) costs.set(`${m[2]}:${m[3]}`, Number(m[1].replaceAll(",", "")));
  }
  return { total, costs };
}

async function finishProfile(s: Session): Promise<ProfileReport> {
  if (!s.profileFile) throw new RpcError(`session ${s.info.id} is not profiling`);
  await exec(s, ["quit"]).catch(() => {});
  await s.emu.exited;
  sessions.delete(s.info.id);
  // the emulator dumps once after boot (<file>.1); the final dump is <file>
  const dir = dirname(s.profileFile);
  const parts = readdirSync(dir)
    .filter((f) => f.startsWith(basename(s.profileFile!)))
    .map((f) => join(dir, f));
  try {
    const [bootPart, mainPart] = [s.profileFile + ".1", s.profileFile];
    if (!parts.includes(bootPart) || !parts.includes(mainPart))
      throw new RpcError(`missing callgrind dumps; found ${parts.join(", ")}`);
    const boot = (await annotate(bootPart, false)).total;
    const [incl, self] = await Promise.all([annotate(mainPart, true), annotate(mainPart, false)]);

    const root = s.info.worktree + "/";
    const functions: ProfileFunction[] = [];
    let interrupts = 0;
    for (const [key, inclusive] of incl.costs) {
      const i = key.lastIndexOf(":");
      const file = key.slice(0, i);
      const name = key.slice(i + 1);
      if (file.endsWith("/emu/core/main.c") && name === "timer_interrupt") interrupts = inclusive;
      // firmware code only: in the worktree, but not the harness (which may be a submodule)
      if (!file.startsWith(root) || file.includes("/emu/core/") || file.includes("/emu/modules/")) continue;
      functions.push({ file: file.slice(root.length), name, inclusive, self: self.costs.get(key) ?? 0 });
    }
    functions.sort((a, b) => b.inclusive - a.inclusive);
    const events = self.total - interrupts;
    return { boot, interrupts, events, total: boot + self.total, functions };
  } finally {
    for (const f of parts) rmSync(f, { force: true });
  }
}

////////////////////////////////////////////////////////////////////////////////
// rpc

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
    case "session.close":
      closeSession(getSession(params.id));
      return {};
    case "session.closeAll":
      for (const s of [...sessions.values()]) closeSession(s);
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
    const rackUsed = s.rack?.members.some((m) => Date.parse(m.info.lastUsedAt) >= cutoff);
    if (Date.parse(s.info.lastUsedAt) < cutoff && !rackUsed) {
      console.log(`closing idle session ${id}`);
      closeSession(s);
    }
  }
}, 60_000).unref();

process.on("SIGTERM", shutdown);
process.on("SIGINT", shutdown);
