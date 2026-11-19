// High level control of one emulated teletype.

import { resolve } from "node:path";
import type { EmuResponse, ProfileReport, SessionInfo } from "./protocol.ts";
import type { RpcClient } from "./rpc.ts";
import { chordReports, reportHex, textReports, type Report } from "./keys.ts";
import { Screen } from "./screen.ts";

// HID reports must be held at least one HID poll period (47ms)
export const DEFAULT_KEY_HOLD_MS = 50;
// screen refresh timer period is 63ms
export const SCREEN_REFRESH_MS = 63;

export type Mode = "live" | "edit" | "pattern" | "preset_write" | "preset_read" | "help" | "off";

export interface State {
  // virtual time in ms since boot
  t: number;
  mode: Mode;
  // CV outputs 1-4 in volts (index 0 = CV 1)
  cv: number[];
  // raw 12-bit DAC values
  cvRaw: number[];
  tr: boolean[];
  trIn: boolean[];
  adc: { in: number; param: number };
  buttonPressed: boolean;
  // events dropped because the firmware's event queue was full
  eventDrops: number;
  // sequence number the next output log entry will get
  logSeq: number;
}

export type LogEntry =
  | { seq: number; t: number; type: "cv"; ch: number; raw: number; volts: number }
  | { seq: number; t: number; type: "tr"; ch: number; high: boolean }
  | { seq: number; t: number; type: "ii_tx" | "ii_rx"; addr: number; data: Uint8Array };

export interface Vars {
  a: number;
  b: number;
  c: number;
  d: number;
  x: number;
  y: number;
  z: number;
  t: number;
  m: number;
  m_act: number;
  in: number;
  param: number;
  scene: number;
  o: number;
  drunk: number;
  flip: number;
  seed: number;
  cv: number[];
  cv_off: number[];
  cv_slew: number[];
  tr: number[];
  tr_time: number[];
  j: number[];
  k: number[];
  // per trigger input (1-8): script muted, and SCRIPT.POL (1 rising, 2 falling, 3 both)
  mutes: number[];
  script_pol: number[];
  patterns: { idx: number; len: number; wrap: number; start: number; end: number; val: number[] }[];
}

export interface WaitOptions {
  timeoutMs?: number;
  stepMs?: number;
}

export class EmulatorError extends Error {}

export const dacToVolts = (raw: number): number => (raw * 10) / 4096;

function checkMs(ms: number) {
  if (!Number.isFinite(ms) || ms < 0) throw new RangeError(`invalid duration: ${ms}ms`);
}

export class Session {
  readonly info: SessionInfo;
  private rpc: RpcClient;
  keyHoldMs = DEFAULT_KEY_HOLD_MS;

  constructor(rpc: RpcClient, info: SessionInfo) {
    this.rpc = rpc;
    this.info = info;
  }

  get id(): string {
    return this.info.id;
  }

  // Runs raw emulator commands (see harness/emu/README.md) and returns their responses.
  async execRaw(...commands: string[]): Promise<EmuResponse[]> {
    const { results } = await this.rpc.call<{ results: EmuResponse[] }>("session.exec", {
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

  async advance(ms: number): Promise<void> {
    checkMs(ms);
    if (ms > 0) await this.exec(`advance ${Math.round(ms)}`);
  }

  // Sends HID reports in order, holding each for holdMs of virtual time.
  async sendReports(reports: Report[], holdMs = this.keyHoldMs): Promise<void> {
    checkMs(holdMs);
    // chunk to keep command lines a reasonable length
    for (let i = 0; i < reports.length; i += 200) {
      const chunk = reports.slice(i, i + 200).map(reportHex);
      await this.exec(`keys ${holdMs} ${chunk.join(" ")}`);
    }
  }

  // Types text as key presses. "\n" presses enter.
  async type(text: string, holdMs?: number): Promise<void> {
    await this.sendReports(textReports(text), holdMs);
  }

  // Presses key chords in order, e.g. key("ctrl-s"), key("alt-shift-p", "enter").
  async key(...chords: string[]): Promise<void> {
    await this.sendReports(chords.flatMap(chordReports));
  }

  // Types a line in live mode followed by enter, then lets the screen refresh.
  async command(line: string): Promise<void> {
    await this.type(line + "\n");
    await this.advance(SCREEN_REFRESH_MS);
  }

  async state(): Promise<State> {
    const [r] = await this.exec("state");
    const cvRaw = r.cv as number[];
    const adc = r.adc as number[];
    return {
      t: r.t as number,
      mode: r.mode as Mode,
      cv: cvRaw.map(dacToVolts),
      cvRaw,
      tr: (r.tr as number[]).map(Boolean),
      trIn: (r.tr_in as number[]).map(Boolean),
      adc: { in: adc[0], param: adc[1] },
      buttonPressed: Boolean(r.button),
      eventDrops: r.event_drops as number,
      logSeq: r.log_seq as number,
    };
  }

  async time(): Promise<number> {
    return (await this.state()).t;
  }

  async mode(): Promise<Mode> {
    return (await this.state()).mode;
  }

  // CV output n (1-4) in volts
  async cv(n: number): Promise<number> {
    return (await this.state()).cv[n - 1];
  }

  // TR output n (1-4)
  async tr(n: number): Promise<boolean> {
    return (await this.state()).tr[n - 1];
  }

  async vars(): Promise<Vars> {
    const [r] = await this.exec("vars");
    const { ok: _ok, ...vars } = r;
    return vars as unknown as Vars;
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

  // Sets trigger input n (1-8) high or low.
  async trIn(n: number, high: boolean): Promise<void> {
    await this.exec(`tr_in ${n} ${high ? 1 : 0}`);
  }

  // Pulses trigger input n (1-8).
  async trigger(n: number, { ms = 10 }: { ms?: number } = {}): Promise<void> {
    checkMs(ms);
    await this.exec(`tr_in ${n} 1`, `advance ${ms}`, `tr_in ${n} 0`);
  }

  // IN jack voltage (0-10V). Read by the firmware every 61ms.
  async setIn(volts: number): Promise<void> {
    await this.setAdc(0, Math.round((Math.min(Math.max(volts, 0), 10) / 10) * 4095));
  }

  // PARAM knob position (0-1). Read by the firmware every 61ms.
  async setParam(position: number): Promise<void> {
    await this.setAdc(1, Math.round(Math.min(Math.max(position, 0), 1) * 4095));
  }

  // raw 12-bit ADC value; channel 0 = IN, 1 = PARAM
  async setAdc(channel: 0 | 1, value: number): Promise<void> {
    await this.exec(`adc ${channel} ${value}`);
  }

  async button(pressed: boolean): Promise<void> {
    await this.exec(`button ${pressed ? 1 : 0}`);
  }

  // Presses and releases the front button.
  async pressButton(holdMs = 50): Promise<void> {
    checkMs(holdMs);
    await this.exec("button 1", `advance ${holdMs}`, "button 0");
  }

  // Registers the bytes an i2c follower at addr returns after being sent a
  // message whose first byte is cmd.
  async iiResponse(addr: number, cmd: number, data: Uint8Array | number[]): Promise<void> {
    await this.exec(`ii_response ${addr} ${cmd} ${Buffer.from(data).toString("hex")}`);
  }

  async screen(): Promise<Screen> {
    const [px, txt] = await this.exec("screen", "screen_text");
    return Screen.fromHex(px.width as number, px.height as number, px.pixels as string, txt.lines as string[]);
  }

  // The 8 screen lines, decoded from pixels by matching the firmware font.
  async screenText(): Promise<string[]> {
    const [r] = await this.exec("screen_text");
    return r.lines as string[];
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

  // Waits until some screen line matches.
  async waitForText(pattern: string | RegExp, opts?: WaitOptions): Promise<string> {
    const re = typeof pattern === "string" ? new RegExp(pattern.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")) : pattern;
    return this.waitFor(async () => (await this.screenText()).find((l) => re.test(l)), {
      stepMs: SCREEN_REFRESH_MS,
      ...opts,
    });
  }

  // Scene in the teletype text format, from the live state or a flash slot.
  async sceneDump(which: "live" | number = "live"): Promise<string> {
    const [r] = await this.exec(`scene_dump ${which}`);
    return Buffer.from(r.scene as string, "hex").toString("utf8");
  }

  // Writes the raw NVRAM image. The path is resolved on the host and must be
  // inside the mounted repo to be visible from both sides.
  async nvramSave(path: string): Promise<void> {
    await this.exec(`nvram_save ${resolve(path)}`);
  }

  // Ends a session started with {profile: true} and returns its instruction counts.
  async finishProfile(): Promise<ProfileReport> {
    return this.rpc.call<ProfileReport>("session.profile", { id: this.id });
  }

  async close(): Promise<void> {
    await this.rpc.call("session.close", { id: this.id }).catch(() => {});
  }
}
