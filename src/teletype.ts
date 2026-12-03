// teletype: USB keyboard, screen, 8 trigger inputs, IN and PARAM, scenes.

import { chordReports, reportHex, textReports, type Report } from "./keys.ts";
import { Screen } from "./screen.ts";
import { checkMs, Instance, type State, type WaitOptions } from "./instance.ts";

// HID reports must be held at least one HID poll period (47ms)
export const DEFAULT_KEY_HOLD_MS = 50;
// screen refresh timer period is 63ms
export const SCREEN_REFRESH_MS = 63;

export type TeletypeMode = "live" | "edit" | "pattern" | "preset_write" | "preset_read" | "help" | "off";

export interface TeletypeState extends State {
  mode: TeletypeMode;
  trIn: boolean[];
  adc: { in: number; param: number };
  buttonPressed: boolean;
}

export interface TeletypeVars {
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

export class TeletypeInstance extends Instance {
  keyHoldMs = DEFAULT_KEY_HOLD_MS;

  override async state(): Promise<TeletypeState> {
    const base = await super.state();
    const r = base.raw;
    const adc = r.adc as number[];
    return {
      ...base,
      mode: r.mode as TeletypeMode,
      trIn: (r.tr_in as number[]).map(Boolean),
      adc: { in: adc[0], param: adc[1] },
      buttonPressed: Boolean((r.buttons as Record<string, number>).front),
    };
  }

  async mode(): Promise<TeletypeMode> {
    return (await this.state()).mode;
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

  async front(pressed: boolean): Promise<void> {
    await this.button("front", pressed);
  }

  // Presses and releases the front button.
  async pressFront(holdMs = 50): Promise<void> {
    checkMs(holdMs);
    await this.exec("button front 1", `advance ${holdMs}`, "button front 0");
  }

  async vars(): Promise<TeletypeVars> {
    const [r] = await this.exec("vars");
    const { ok: _ok, ...vars } = r;
    return vars as unknown as TeletypeVars;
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
}

export interface TeletypeOptions {
  // scene slot -> scene text (teletype scene file format), loaded into flash before boot
  scenes?: Record<number, string>;
  // shorthand for scenes: {0: scene}
  scene?: string;
  // flash slot to boot into
  sceneSelect?: number;
}

export function teletypeSetup(opts: TeletypeOptions): string[] {
  const hex = (t: string) => Buffer.from(t, "utf8").toString("hex");
  const scenes: Record<string, string> = {};
  if (opts.scene !== undefined) scenes["0"] = opts.scene;
  for (const [slot, text] of Object.entries(opts.scenes ?? {})) scenes[slot] = text;
  const cmds = Object.entries(scenes).map(([slot, text]) => `scene_load ${slot} ${hex(text)}`);
  if (opts.sceneSelect !== undefined) cmds.push(`scene_select ${opts.sceneSelect}`);
  return cmds;
}

// Builds a scene file from scripts keyed by name ("1"-"9", "A"-"E", "M", "I").
export function teletypeScene(scripts: Record<string, string[]>, description = "TEST SCENE"): string {
  const parts = [description, ""];
  for (const [name, lines] of Object.entries(scripts)) parts.push(`#${name}`, ...lines, "");
  return parts.join("\n");
}
