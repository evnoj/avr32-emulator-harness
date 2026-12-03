// The harness daemon. Runs in the harness container and manages emulated
// modules for one artifact directory, mounted at /artifacts. It serves
// newline-delimited JSON-RPC on a TCP port that the container publishes.
//
// An instance is one running module: one emulator process, started from a
// built artifact. Every instance belongs to a rack, which shares an i2c bus and
// a clock. Whichever member advances time drives the others in lockstep, one
// millisecond at a time, and i2c transfers to another member's follower
// address are delivered to it synchronously. An instance started alone is a
// rack of one.
//
// The daemon never builds anything: it is handed artifacts and runs them.

import { spawn } from "node:child_process";
import { closeSync, existsSync, mkdtempSync, openSync, readdirSync, readFileSync, readSync, rmSync, writeFileSync } from "node:fs";
import { createServer, type Socket } from "node:net";
import { tmpdir } from "node:os";
import { basename, dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { EmuProcess } from "./emu-process.ts";
import {
  ARTIFACTS_MOUNT,
  AVR32EMU,
  DAEMON_PORT,
  EMU_PROTOCOL,
  PROTOCOL_VERSION,
  type Backend,
  type EmuResponse,
  type HelloParams,
  type HelloResult,
  type InstanceCreateParams,
  type InstanceExecParams,
  type InstanceInfo,
  type ModuleName,
  type ProfileFunction,
  type ProfileReport,
  type RackCreateParams,
  type RackInfo,
  type RpcRequest,
  type RpcResponse,
} from "./protocol.ts";

const TOKEN = process.env.HARNESS_TOKEN ?? "";
// an instance nobody has used for this long is closed
const INSTANCE_IDLE_MS = Number(process.env.HARNESS_INSTANCE_IDLE_MS ?? 2 * 60 * 60 * 1000);
// the daemon (and with it the container) exits after this long with no
// instances and no clients
const EXIT_IDLE_MS = Number(process.env.HARNESS_EXIT_IDLE_MS ?? 10 * 60 * 1000);
const SCRATCH = mkdtempSync(join(tmpdir(), "avr32-harness-"));

class RpcError extends Error {
  output?: string;
  constructor(message: string, output?: string) {
    super(message);
    this.output = output;
  }
}

interface Instance {
  info: InstanceInfo;
  emu: EmuProcess;
  rack: Rack;
  profileFile?: string;
  followerAddr: number;
}

interface Rack {
  id: string;
  name?: string;
  members: Instance[];
  // commands for any member are serialized on the rack
  queue: Promise<unknown>;
  // the i2c bus is switched on once there is someone to talk to
  bus: boolean;
}

const instances = new Map<string, Instance>();
const racks = new Map<string, Rack>();
let nextInstanceId = 1;
let nextRackId = 1;
let clients = 0;
let lastActivity = Date.now();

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

////////////////////////////////////////////////////////////////////////////////
// artifacts

function artifactPath(artifact: string): string {
  const path = resolve(ARTIFACTS_MOUNT, artifact);
  if (!path.startsWith(ARTIFACTS_MOUNT + "/")) throw new RpcError(`artifact ${artifact} is outside the artifact directory`);
  if (!existsSync(path)) throw new RpcError(`artifact ${artifact} not found in the artifact directory; build it first`);
  return path;
}

// Both kinds of artifact are ELF files: the firmware's own is big-endian
// AVR32 (e_machine 185, or the pre-assignment 0x18ad), the native backend's is
// a Linux executable.
function artifactBackend(path: string): Backend {
  const head = Buffer.alloc(20);
  const fd = openSync(path, "r");
  try {
    readSync(fd, head, 0, 20, 0);
  } finally {
    closeSync(fd);
  }
  if (head.readUInt32BE(0) !== 0x7f454c46) throw new RpcError(`${basename(path)} is not an ELF file`);
  const bigEndian = head[5] === 2;
  const machine = bigEndian ? head.readUInt16BE(18) : head.readUInt16LE(18);
  return bigEndian && (machine === 185 || machine === 0x18ad) ? "avr32" : "native";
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

function spawnEmu(path: string, backend: Backend, profileFile?: string): EmuProcess {
  if (backend === "avr32") return new EmuProcess(AVR32EMU, ["-s", "auto", path]);
  if (!profileFile) return new EmuProcess(path);
  return new EmuProcess("valgrind", [
    "--tool=callgrind",
    "--separate-recs=1",
    `--callgrind-out-file=${profileFile}`,
    ...PROFILE_MOCKS.map((f) => `--toggle-collect=${f}`),
    path,
  ]);
}

async function execOk(emu: EmuProcess, commands: string[]): Promise<EmuResponse[]> {
  const results = await emu.exec(commands);
  const failed = results.findIndex((r) => !r.ok);
  if (failed >= 0) throw new RpcError(`${commands[failed].split(" ")[0]}: ${results[failed].error}`);
  return results;
}

// Asks a fresh emulator what it is, and refuses one built for another harness.
async function hello(emu: EmuProcess, artifact: string): Promise<ModuleName> {
  const [r] = await emu.exec(["hello"]);
  if (!r.ok || r.protocol !== EMU_PROTOCOL)
    throw new RpcError(
      `${artifact} speaks emulator protocol ${r.ok ? r.protocol : "(none)"}, this harness ${EMU_PROTOCOL}; rebuild it with this harness`,
    );
  return r.module as ModuleName;
}

const hex = (text: string) => Buffer.from(text, "utf8").toString("hex");

////////////////////////////////////////////////////////////////////////////////
// instances and racks

function getInstance(ref: string): Instance {
  const i = instances.get(ref) ?? [...instances.values()].find((x) => x.info.name === ref);
  if (!i) throw new RpcError(`no such instance: ${ref}`);
  return i;
}

function findRack(ref: string): Rack | undefined {
  return racks.get(ref) ?? [...racks.values()].find((r) => r.name === ref);
}

function getRack(ref: string): Rack {
  const r = findRack(ref);
  if (!r) throw new RpcError(`no such rack: ${ref}`);
  return r;
}

function newRack(name?: string): Rack {
  if (name !== undefined && (findRack(name) || /^r\d+$/.test(name))) throw new RpcError(`rack name ${name} is taken`);
  const rack: Rack = { id: `r${nextRackId++}`, name, members: [], queue: Promise.resolve(), bus: false };
  racks.set(rack.id, rack);
  return rack;
}

const rackInfo = (r: Rack): RackInfo => ({ id: r.id, name: r.name, instances: r.members.map((m) => m.info.id) });

function enqueue<T>(rack: Rack, fn: () => Promise<T>): Promise<T> {
  const next = rack.queue.catch(() => {}).then(fn);
  rack.queue = next;
  return next;
}

function exec(i: Instance, commands: string[]): Promise<EmuResponse[]> {
  i.info.lastUsedAt = new Date().toISOString();
  return enqueue(i.rack, () => i.emu.exec(commands));
}

// Loads an ansible preset into flash by booting once and saving nvram, as the
// firmware's preset loading (USB disk mode) only works on initialized flash.
async function presetNvram(path: string, backend: Backend, p: InstanceCreateParams, nvram?: string): Promise<string> {
  const file = join(SCRATCH, `preset-${nextInstanceId}-${Date.now()}.nvram`);
  const emu = spawnEmu(path, backend);
  try {
    if ((await hello(emu, p.artifact)) !== "ansible") throw new RpcError("preset is only supported for ansible");
    await execOk(emu, [...(nvram ? [`nvram_load ${nvram}`] : []), "boot", `preset_load ${hex(p.preset!)}`, `nvram_save ${file}`]);
  } finally {
    emu.kill();
  }
  return file;
}

// Starts an emulator for an artifact and boots it; it isn't in a rack yet.
async function startInstance(p: InstanceCreateParams, rack: Rack): Promise<Instance> {
  if (p.name !== undefined) {
    if (/^i\d+$/.test(p.name) || [...instances.values()].some((x) => x.info.name === p.name))
      throw new RpcError(`instance name ${p.name} is taken`);
  }
  const path = artifactPath(p.artifact);
  const backend = artifactBackend(path);
  if (p.profile && backend !== "native") throw new RpcError("profiling (callgrind) is only supported by the native backend");

  const id = `i${nextInstanceId++}`;
  const scratch: string[] = [];
  let nvram: string | undefined;
  if (p.nvram) {
    nvram = join(SCRATCH, `${id}.nvram`);
    writeFileSync(nvram, Buffer.from(p.nvram, "base64"));
    scratch.push(nvram);
  }
  if (p.preset) {
    nvram = await presetNvram(path, backend, p, nvram);
    scratch.push(nvram);
  }

  const profileFile = p.profile ? join(SCRATCH, `callgrind.${id}.out`) : undefined;
  const emu = spawnEmu(path, backend, profileFile);
  const now = new Date().toISOString();
  try {
    const module = await hello(emu, p.artifact);
    const inst: Instance = {
      info: { id, name: p.name, module, backend, artifact: p.artifact, pid: emu.pid, rack: rack.id, createdAt: now, lastUsedAt: now },
      emu,
      rack,
      profileFile,
      followerAddr: -1,
    };
    emu.onFollowerAddr = (addr) => (inst.followerAddr = addr);
    emu.child.on("exit", () => {
      instances.delete(id);
      leaveRack(inst);
      for (const f of scratch) rmSync(f, { force: true });
      lastActivity = Date.now();
    });
    const commands = [...(nvram ? [`nvram_load ${nvram}`] : []), ...(p.setup ?? [])];
    if (p.boot !== false) commands.push("boot");
    await execOk(emu, commands);
    return inst;
  } catch (e) {
    emu.kill();
    throw e;
  }
}

function leaveRack(i: Instance) {
  const rack = i.rack;
  rack.members = rack.members.filter((m) => m !== i);
  if (!rack.members.length) racks.delete(rack.id);
}

async function time(emu: EmuProcess): Promise<number> {
  const [r] = await execOk(emu, ["state"]);
  return r.t as number;
}

async function busOn(i: Instance) {
  i.emu.busHandler = (req) => serveBus(i, req);
  await execOk(i.emu, ["bus 1"]);
}

// Adds a booted instance to its rack: aligns its clock with the members
// already there, then connects it to the bus. Runs on the rack's queue.
async function joinRack(i: Instance) {
  const rack = i.rack;
  if (rack.members.length) {
    const [ti, tr] = [await time(i.emu), await time(rack.members[0].emu)];
    if (ti < tr) await execOk(i.emu, [`follow ${tr - ti}`]);
    else if (tr < ti) for (const m of rack.members) await execOk(m.emu, [`follow ${ti - tr}`]);
    if (!rack.bus) {
      for (const m of rack.members) await busOn(m);
      rack.bus = true;
    }
    await busOn(i);
  }
  rack.members.push(i);
  instances.set(i.info.id, i);
}

async function createInstance(p: InstanceCreateParams): Promise<InstanceInfo> {
  const existing = p.rack !== undefined ? findRack(p.rack) : undefined;
  if (existing?.members.length && p.boot === false) throw new RpcError("an instance joining a running rack must boot");
  const rack = existing ?? newRack(p.rack);
  try {
    const inst = await startInstance(p, rack);
    try {
      await enqueue(rack, () => joinRack(inst));
    } catch (e) {
      inst.emu.kill();
      throw e;
    }
    return inst.info;
  } catch (e) {
    if (!rack.members.length) racks.delete(rack.id);
    throw e;
  }
}

async function createRack(p: RackCreateParams): Promise<{ rack: RackInfo; instances: InstanceInfo[] }> {
  if (!p.instances?.length) throw new RpcError("a rack needs at least one instance");
  const rack = newRack(p.name);
  const started: Instance[] = [];
  try {
    // power on everything, then connect: no member sees the bus half built
    for (const ip of p.instances) started.push(await startInstance({ ...ip, boot: true }, rack));
    await enqueue(rack, async () => {
      for (const inst of started) await joinRack(inst);
    });
  } catch (e) {
    for (const inst of started) inst.emu.kill();
    racks.delete(rack.id);
    throw e;
  }
  return { rack: rackInfo(rack), instances: started.map((s) => s.info) };
}

// a bus request from rack member s
async function serveBus(s: Instance, req: string): Promise<string> {
  const others = s.rack.members.filter((m) => m !== s && m.emu.alive);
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

// Advances a rack's clock: one member drives, the bus ticks carry the rest.
async function advanceRack(rack: Rack, ms: number) {
  const driver = rack.members.find((m) => m.emu.alive);
  if (!driver) throw new RpcError(`rack ${rack.id} has no running instance`);
  for (const m of rack.members) m.info.lastUsedAt = new Date().toISOString();
  await enqueue(rack, () => execOk(driver.emu, [`advance ${Math.round(ms)}`]));
}

async function saveNvram(i: Instance): Promise<string> {
  const file = join(SCRATCH, `${i.info.id}.save.nvram`);
  try {
    const [r] = await exec(i, [`nvram_save ${file}`]);
    if (!r.ok) throw new RpcError(`nvram_save: ${r.error}`);
    return readFileSync(file).toString("base64");
  } finally {
    rmSync(file, { force: true });
  }
}

function closeInstance(i: Instance) {
  i.emu.kill();
  instances.delete(i.info.id);
  leaveRack(i);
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

// build-native compiles the firmware mounted at /src, so that is where the
// debug info says firmware code lives
const FIRMWARE_ROOT = "/src/";

async function finishProfile(i: Instance): Promise<ProfileReport> {
  if (!i.profileFile) throw new RpcError(`instance ${i.info.id} is not profiling`);
  await exec(i, ["quit"]).catch(() => {});
  await i.emu.exited;
  // the emulator dumps once after boot (<file>.1); the final dump is <file>
  const dir = dirname(i.profileFile);
  const parts = readdirSync(dir)
    .filter((f) => f.startsWith(basename(i.profileFile!)))
    .map((f) => join(dir, f));
  try {
    const [bootPart, mainPart] = [i.profileFile + ".1", i.profileFile];
    if (!parts.includes(bootPart) || !parts.includes(mainPart))
      throw new RpcError(`missing callgrind dumps; found ${parts.join(", ")}`);
    const boot = (await annotate(bootPart, false)).total;
    const [incl, self] = await Promise.all([annotate(mainPart, true), annotate(mainPart, false)]);

    const functions: ProfileFunction[] = [];
    let interrupts = 0;
    for (const [key, inclusive] of incl.costs) {
      const c = key.lastIndexOf(":");
      const file = key.slice(0, c);
      const name = key.slice(c + 1);
      if (file.endsWith("/emu/core/main.c") && name === "timer_interrupt") interrupts = inclusive;
      // firmware code only, not the harness's mock hardware
      if (!file.startsWith(FIRMWARE_ROOT)) continue;
      functions.push({ file: file.slice(FIRMWARE_ROOT.length), name, inclusive, self: self.costs.get(key) ?? 0 });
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
    case "instance.create":
      return createInstance(params as InstanceCreateParams);
    case "instance.list":
      return [...instances.values()].map((i) => i.info);
    case "instance.exec": {
      const { id, commands } = params as InstanceExecParams;
      return { results: await exec(getInstance(id), commands) };
    }
    case "instance.nvram":
      return { data: await saveNvram(getInstance(params.id)) };
    case "instance.profile":
      return finishProfile(getInstance(params.id));
    case "instance.close":
      closeInstance(getInstance(params.id));
      return {};
    case "instance.closeAll":
      for (const i of [...instances.values()]) closeInstance(i);
      return {};
    case "rack.create":
      return createRack(params as RackCreateParams);
    case "rack.list":
      return [...racks.values()].filter((r) => r.members.length).map(rackInfo);
    case "rack.advance":
      await advanceRack(getRack(params.rack), params.ms);
      return {};
    case "rack.close":
      for (const i of [...getRack(params.rack).members]) closeInstance(i);
      return {};
    case "shutdown":
      setTimeout(() => shutdown(), 50);
      return {};
    default:
      throw new RpcError(`unknown method: ${method}`);
  }
}

function serve(sock: Socket) {
  let authed = false;
  clients++;
  sock.on("close", () => {
    clients--;
    lastActivity = Date.now();
  });
  const lines = createInterface({ input: sock });
  lines.on("error", () => {});
  lines.on("line", async (line) => {
    let req: RpcRequest;
    try {
      req = JSON.parse(line);
    } catch {
      return;
    }
    lastActivity = Date.now();
    let res: RpcResponse;
    try {
      if (req.method === "hello") {
        const p = req.params as HelloParams;
        if (!TOKEN || p?.token !== TOKEN) throw new RpcError("bad token");
        authed = true;
        res = { id: req.id, result: { protocol: PROTOCOL_VERSION, pid: process.pid } satisfies HelloResult };
      } else if (!authed) {
        throw new RpcError("say hello first");
      } else {
        res = { id: req.id, result: await handle(req.method, req.params) };
      }
    } catch (e) {
      const err = e as RpcError;
      res = { id: req.id, error: { message: err.message, output: err.output } };
    }
    if (!sock.destroyed) sock.write(JSON.stringify(res) + "\n");
    if (!authed) sock.end();
  });
  sock.on("error", () => {});
}

function shutdown() {
  for (const i of instances.values()) i.emu.kill();
  rmSync(SCRATCH, { recursive: true, force: true });
  process.exit(0);
}

const server = createServer(serve);
// all interfaces: the container runtime publishes this port to the host's loopback
server.listen(DAEMON_PORT, "0.0.0.0", () => console.log(`avr32-harness daemon ${process.pid} listening on ${DAEMON_PORT}`));

setInterval(() => {
  const cutoff = Date.now() - INSTANCE_IDLE_MS;
  for (const [id, i] of instances) {
    const rackUsed = i.rack.members.some((m) => Date.parse(m.info.lastUsedAt) >= cutoff);
    if (!rackUsed) {
      console.log(`closing idle instance ${id}`);
      closeInstance(i);
    }
  }
  if (!instances.size && !clients && Date.now() - lastActivity > EXIT_IDLE_MS) {
    console.log("idle; exiting");
    shutdown();
  }
}, 30_000).unref();

process.on("SIGTERM", shutdown);
process.on("SIGINT", shutdown);
