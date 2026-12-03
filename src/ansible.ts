// ansible: grid (kria, mp, es), arc (levels, cycles), midi and teletype
// follower apps; 2 trigger inputs, 2 keys, a mode button; presets as JSON.

import { checkMs, Instance, type State } from "./instance.ts";

export type AnsibleMode =
  | "kria"
  | "mp"
  | "es"
  | "levels"
  | "cycles"
  | "midi_standard"
  | "midi_arp"
  | "tt"
  | "usb_disk"
  | "off";

export interface AnsibleState extends State {
  mode: AnsibleMode;
  connected: "none" | "grid" | "arc" | "midi" | "flash";
  trIn: boolean[];
  // a cable in IN1 (kria: clock from IN1 instead of internal)
  in1Patched: boolean;
  // the two mode LEDs
  leds: boolean[];
  buttons: { key1: boolean; key2: boolean; front: boolean };
}

// ansible scans its keys and front button every 50ms
export const KEY_SCAN_MS = 50;
// the front button counts as held after 8 key scans
export const FRONT_LONG_MS = 8 * KEY_SCAN_MS;

export class AnsibleInstance extends Instance {
  override async state(): Promise<AnsibleState> {
    const base = await super.state();
    const r = base.raw;
    const b = r.buttons as Record<string, number>;
    return {
      ...base,
      mode: r.mode as AnsibleMode,
      connected: r.connected as AnsibleState["connected"],
      trIn: (r.tr_in as number[]).map(Boolean),
      in1Patched: Boolean(r.in1_patched),
      leds: (r.leds as number[]).map(Boolean),
      buttons: { key1: Boolean(b.key1), key2: Boolean(b.key2), front: Boolean(b.front) },
    };
  }

  async mode(): Promise<AnsibleMode> {
    return (await this.state()).mode;
  }

  // Presses and releases key 1 or 2.
  async pressKey(n: 1 | 2, holdMs = 2 * KEY_SCAN_MS): Promise<void> {
    await this.pressButton(`key${n}`, holdMs, 2 * KEY_SCAN_MS);
  }

  // A short press of the front (mode) button.
  async pressFront(holdMs = 2 * KEY_SCAN_MS): Promise<void> {
    checkMs(holdMs);
    if (holdMs >= FRONT_LONG_MS) throw new RangeError(`a ${holdMs}ms press is a long press`);
    await this.pressButton("front", holdMs, 2 * KEY_SCAN_MS);
  }

  // A long press of the front button (e.g. switch apps).
  async longPressFront(holdMs = FRONT_LONG_MS + 2 * KEY_SCAN_MS): Promise<void> {
    await this.pressButton("front", holdMs, 2 * KEY_SCAN_MS);
  }

  // Patches or unpatches a cable into IN1, which apps use to select an
  // external clock. Seen at the next key scan.
  async patchIn1(patched: boolean): Promise<void> {
    await this.exec(`patch 1 ${patched ? 1 : 0}`, `advance ${KEY_SCAN_MS + 1}`);
  }

  // The full preset (all apps, as stored in flash), in the format of ansible's
  // USB preset files.
  async presetDump(): Promise<any> {
    const [r] = await this.exec("preset_dump");
    return JSON.parse(Buffer.from(r.json as string, "hex").toString("utf8"));
  }
}

export interface AnsibleOptions {
  // preset JSON (an ansible-preset.json file's text, or its parsed object),
  // loaded into flash before boot. Text must be indented: the firmware's reader
  // rejects compact JSON.
  preset?: string | object;
}
