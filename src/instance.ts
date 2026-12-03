// High level control of one emulated module (an instance) and of the rack it
// lives in. Module specific instances (teletype.ts, ansible.ts) extend Instance.

import { writeFileSync } from "node:fs";
import type { EmuResponse, InstanceInfo, ModuleName, ProfileReport, RackInfo } from "./protocol.ts";
import type { RpcClient } from "./rpc.ts";
import { encodePng } from "./screen.ts";

export interface State {
  module: ModuleName;
  // virtual time in ms since boot
  t: number;
  booted: boolean;
  // CV outputs 1-4 in volts (index 0 = CV 1)
  cv: number[];
  // raw 12-bit DAC values
  cvRaw: number[];
  tr: boolean[];
  // i2c follower address (7 bit), or -1
  iiAddr: number;
  // monome serial device attached: "none" | "grid" | "arc"
  monome: string;
  // events dropped because the firmware's event queue was full
  eventDrops: number;
  // sequence number the next output log entry will get
  logSeq: number;
  // the emulator's full state reply, including module specific fields
  raw: EmuResponse;
}

export type LogEntry =
  | { seq: number; t: number; type: "cv"; ch: number; raw: number; volts: number }
  | { seq: number; t: number; type: "tr"; ch: number; high: boolean }
  | { seq: number; t: number; type: "ii_tx" | "ii_rx"; addr: number; data: Uint8Array };

export interface WaitOptions {
  timeoutMs?: number;
  stepMs?: number;
}

export class EmulatorError extends Error {}

export const dacToVolts = (raw: number): number => (raw * 10) / 4096;

export function checkMs(ms: number) {
  if (!Number.isFinite(ms) || ms < 0) throw new RangeError(`invalid duration: ${ms}ms`);
}

// key and button scans: grid keys are polled every 20ms, ansible's panel keys
// every 50ms
const GRID_POLL_MS = 20;

// A rack: instances sharing an i2c bus and a clock. Every instance is in one;
// an instance started alone is a rack of one.
export class Rack {
  readonly info: RackInfo;
  private rpc: RpcClient;
  // the members this client started together (see Harness.rack)
  readonly instances: Instance[];

  constructor(rpc: RpcClient, info: RackInfo, instances: Instance[] = []) {
    this.rpc = rpc;
    this.info = info;
    this.instances = instances;
  }

  get id(): string {
    return this.info.id;
  }

  get name(): string | undefined {
    return this.info.name;
  }

  // Advances virtual time for every module in the rack.
  async advance(ms: number): Promise<void> {
    checkMs(ms);
    if (ms > 0) await this.rpc.call("rack.advance", { rack: this.id, ms });
  }

  // Closes every instance in the rack.
  async close(): Promise<void> {
    await this.rpc.call("rack.close", { rack: this.id }).catch(() => {});
  }
}

export class Instance {
  readonly info: InstanceInfo;
  protected rpc: RpcClient;
  readonly grid: Grid;
  readonly arc: Arc;

  constructor(rpc: RpcClient, info: InstanceInfo) {
    this.rpc = rpc;
    this.info = info;
    this.grid = new Grid(this);
    this.arc = new Arc(this);
  }

  get id(): string {
    return this.info.id;
  }

  get name(): string | undefined {
    return this.info.name;
  }

  // id of the rack this instance is in
  get rack(): string {
    return this.info.rack;
  }

  get module(): ModuleName {
    return this.info.module;
  }

  // Runs raw emulator commands (see emu/README.md) and returns their responses.
  async execRaw(...commands: string[]): Promise<EmuResponse[]> {
    const { results } = await this.rpc.call<{ results: EmuResponse[] }>("instance.exec", {
      id: this.id,
      commands,
    });
    return results;
  }

  // Like execRaw, but throws on the first failed command.
  async exec(...commands: string[]): Promise<EmuResponse[]> {
    const results = await this.execRaw(...commands);
    const failed = results.findIndex((r) => !r.ok);
    if (failed >= 0) throw new EmulatorError(`${commands[failed].split(" ")[0]}: ${results[failed].error}`);
    return results;
  }

  // Advances virtual time. Time belongs to the rack, so the other modules in
  // this instance's rack advance too.
  async advance(ms: number): Promise<void> {
    checkMs(ms);
    if (ms > 0) await this.exec(`advance ${Math.round(ms)}`);
  }

  async state(): Promise<State> {
    const [r] = await this.exec("state");
    const cvRaw = r.cv as number[];
    return {
      module: r.module as ModuleName,
      t: r.t as number,
      booted: r.booted as boolean,
      cv: cvRaw.map(dacToVolts),
      cvRaw,
      tr: (r.tr as number[]).map(Boolean),
      iiAddr: r.ii_addr as number,
      monome: r.monome as string,
      eventDrops: r.event_drops as number,
      logSeq: r.log_seq as number,
      raw: r,
    };
  }

  async time(): Promise<number> {
    return (await this.state()).t;
  }

  // CV output n (1-4) in volts
  async cv(n: number): Promise<number> {
    return (await this.state()).cv[n - 1];
  }

  // TR output n (1-4)
  async tr(n: number): Promise<boolean> {
    return (await this.state()).tr[n - 1];
  }

  // Output changes (CV, TR, i2c) with sequence numbers >= since. The emulator
  // keeps the last 65536 changes; asking for older ones throws.
  async log(since = 0, types?: LogEntry["type"][]): Promise<LogEntry[]> {
    const entries: LogEntry[] = [];
    let next = since;
    for (;;) {
      const [r] = await this.exec(`log ${next} 10000`);
      if (next === since && (r.oldest as number) > since)
        throw new Error(`log entries ${since}-${(r.oldest as number) - 1} were discarded; read the log more often`);
      const raw = r.entries as Record<string, any>[];
      for (const e of raw) {
        let entry: LogEntry;
        if (e.type === "cv")
          entry = { seq: e.seq, t: e.t, type: "cv", ch: e.ch + 1, raw: e.value, volts: dacToVolts(e.value) };
        else if (e.type === "tr") entry = { seq: e.seq, t: e.t, type: "tr", ch: e.ch + 1, high: e.value !== 0 };
        else entry = { seq: e.seq, t: e.t, type: e.type, addr: e.addr, data: Buffer.from(e.data, "hex") };
        if (!types || types.includes(entry.type)) entries.push(entry);
      }
      next = r.next as number;
      if (raw.length < 10000) return entries;
    }
  }

  // Sets trigger input n high or low.
  async trIn(n: number, high: boolean): Promise<void> {
    await this.exec(`tr_in ${n} ${high ? 1 : 0}`);
  }

  // Pulses trigger input n.
  async trigger(n: number, { ms = 10 }: { ms?: number } = {}): Promise<void> {
    checkMs(ms);
    await this.exec(`tr_in ${n} 1`, `advance ${ms}`, `tr_in ${n} 0`);
  }

  // Presses or releases a panel button (module specific names, e.g. "front").
  async button(name: string, pressed: boolean): Promise<void> {
    await this.exec(`button ${name} ${pressed ? 1 : 0}`);
  }

  // Presses a button for holdMs, then releases it and lets the firmware see it.
  async pressButton(name: string, holdMs = 100, afterMs = 60): Promise<void> {
    checkMs(holdMs);
    checkMs(afterMs);
    await this.exec(`button ${name} 1`, `advance ${holdMs}`, `button ${name} 0`, `advance ${afterMs}`);
  }

  // Registers the bytes an i2c follower at addr (not emulated in this rack)
  // returns after being sent a message whose first byte is cmd.
  async iiResponse(addr: number, cmd: number, data: Uint8Array | number[]): Promise<void> {
    await this.exec(`ii_response ${addr} ${cmd} ${Buffer.from(data).toString("hex")}`);
  }

  // Acts as an i2c leader writing to this module's follower address.
  async iiWrite(addr: number, data: Uint8Array | number[]): Promise<boolean> {
    const [r] = await this.exec(`ii_write ${addr} ${Buffer.from(data).toString("hex")}`);
    return r.handled as boolean;
  }

  // Acts as an i2c leader reading from this module's follower address.
  async iiRead(addr: number, len: number): Promise<Uint8Array> {
    const [r] = await this.exec(`ii_read ${addr} ${len}`);
    if (!r.handled) throw new Error(`no follower at 0x${addr.toString(16)}`);
    return Buffer.from(r.data as string, "hex");
  }

  // Advances time in steps until check() is truthy; returns its value.
  async waitFor<T>(
    check: () => Promise<T | undefined | null | false>,
    { timeoutMs = 5000, stepMs = 10 }: WaitOptions = {},
  ): Promise<T> {
    for (let waited = 0; ; waited += stepMs) {
      const v = await check();
      if (v) return v;
      if (waited >= timeoutMs) throw new Error(`condition not met after ${timeoutMs}ms of virtual time`);
      await this.advance(stepMs);
    }
  }

  // The raw NVRAM image (the firmware's flash storage).
  async nvram(): Promise<Uint8Array> {
    const { data } = await this.rpc.call<{ data: string }>("instance.nvram", { id: this.id });
    return Buffer.from(data, "base64");
  }

  // Writes the raw NVRAM image to a file on the host.
  async nvramSave(path: string): Promise<void> {
    writeFileSync(path, await this.nvram());
  }

  // Ends an instance started with {profile: true} and returns its instruction counts.
  async finishProfile(): Promise<ProfileReport> {
    return this.rpc.call<ProfileReport>("instance.profile", { id: this.id });
  }

  async close(): Promise<void> {
    await this.rpc.call("instance.close", { id: this.id }).catch(() => {});
  }
}

////////////////////////////////////////////////////////////////////////////////
// monome devices on the module's USB port

export class GridLeds {
  readonly cols: number;
  readonly rows: number;
  // brightness 0-15, levels[y][x]
  readonly levels: number[][];

  constructor(cols: number, rows: number, hex: string) {
    this.cols = cols;
    this.rows = rows;
    this.levels = [];
    for (let y = 0; y < rows; y++) {
      const row: number[] = [];
      for (let x = 0; x < cols; x++) row.push(parseInt(hex[y * cols + x], 16));
      this.levels.push(row);
    }
  }

  at(x: number, y: number): number {
    return this.levels[y][x];
  }

  // one hex digit of brightness per key, '.' for off
  ascii(): string {
    return this.levels.map((row) => row.map((v) => (v ? v.toString(16) : ".")).join(" ")).join("\n");
  }

  png(scale = 16): Buffer {
    const w = this.cols * scale;
    const h = this.rows * scale;
    const px = new Uint8Array(w * h);
    for (let y = 0; y < h; y++)
      for (let x = 0; x < w; x++) {
        const gx = Math.floor(x / scale);
        const gy = Math.floor(y / scale);
        // a gap between keys
        const edge = x % scale === 0 || y % scale === 0;
        px[y * w + x] = edge ? 0 : 24 + this.levels[gy][gx] * 15;
      }
    return encodePng(w, h, px);
  }
}

export class Grid {
  private s: Instance;
  constructor(s: Instance) {
    this.s = s;
  }

  async connect({ cols = 16, rows = 8, varibright = true } = {}): Promise<void> {
    await this.s.exec(`grid_connect ${cols} ${rows} ${varibright ? 1 : 0}`, "advance 10");
  }

  async disconnect(): Promise<void> {
    await this.s.exec("monome_disconnect");
  }

  // Sends a key down or up; the firmware polls the grid every 20ms.
  async key(x: number, y: number, down: boolean): Promise<void> {
    await this.s.exec(`grid_key ${x} ${y} ${down ? 1 : 0}`);
  }

  // Presses and releases a key, and lets the firmware handle both.
  async press(x: number, y: number, { holdMs = 50 } = {}): Promise<void> {
    checkMs(holdMs);
    await this.s.exec(
      `grid_key ${x} ${y} 1`,
      `advance ${Math.max(holdMs, GRID_POLL_MS + 1)}`,
      `grid_key ${x} ${y} 0`,
      `advance ${GRID_POLL_MS + 1}`,
    );
  }

  // Holds down several keys together (e.g. a hold-and-press gesture), then
  // releases them in reverse order.
  async chord(keys: [number, number][], { holdMs = 50 } = {}): Promise<void> {
    const step = `advance ${GRID_POLL_MS + 1}`;
    await this.s.exec(
      ...keys.flatMap(([x, y]) => [`grid_key ${x} ${y} 1`, step]),
      `advance ${holdMs}`,
      ...[...keys].reverse().flatMap(([x, y]) => [`grid_key ${x} ${y} 0`, step]),
    );
  }

  // LED levels; the firmware refreshes the grid every 30ms when dirty.
  async leds(): Promise<GridLeds> {
    const [r] = await this.s.exec("grid_leds");
    return new GridLeds(r.cols as number, r.rows as number, r.levels as string);
  }
}

export class Arc {
  private s: Instance;
  constructor(s: Instance) {
    this.s = s;
  }

  async connect({ encoders = 4 } = {}): Promise<void> {
    await this.s.exec(`arc_connect ${encoders}`, "advance 10");
  }

  async disconnect(): Promise<void> {
    await this.s.exec("monome_disconnect");
  }

  // Turns encoder n (0-based) by delta ticks, in steps the protocol allows.
  async turn(n: number, delta: number): Promise<void> {
    const cmds: string[] = [];
    while (delta !== 0) {
      const d = Math.max(-128, Math.min(127, delta));
      cmds.push(`arc_turn ${n} ${d}`, `advance ${GRID_POLL_MS + 1}`);
      delta -= d;
    }
    if (cmds.length) await this.s.exec(...cmds);
  }

  // LED levels 0-15, rings[n][0..63]
  async leds(): Promise<number[][]> {
    const [r] = await this.s.exec("arc_leds");
    const hex = r.levels as string;
    const encs = r.encs as number;
    return Array.from({ length: encs }, (_, n) =>
      Array.from({ length: 64 }, (_, i) => parseInt(hex[n * 64 + i], 16)),
    );
  }
}
