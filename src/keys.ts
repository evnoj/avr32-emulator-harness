// Conversion of text and key chords to USB HID boot keyboard reports.
//
// A report is 8 bytes: [modifiers, reserved, key1..key6].
// Chords name physical keys, e.g. "ctrl-s", "alt-shift-p", "shift-f1", "capslock-x".
// Note that this firmware swaps the meaning of alt and win/cmd in its key bindings
// (module/keyboard_helper.h), so a binding documented as "alt-x" is triggered by the
// physical win key ("win-x" here) and vice versa.

export const MOD = {
  ctrl: 0x01,
  shift: 0x02,
  alt: 0x04,
  win: 0x08,
  rctrl: 0x10,
  rshift: 0x20,
  ralt: 0x40,
  rwin: 0x80,
} as const;

const MOD_ALIASES: Record<string, keyof typeof MOD> = {
  control: "ctrl",
  lctrl: "ctrl",
  lshift: "shift",
  lalt: "alt",
  option: "alt",
  opt: "alt",
  gui: "win",
  super: "win",
  cmd: "win",
  meta: "win",
  lwin: "win",
};

export const KEY: Record<string, number> = {
  enter: 0x28,
  return: 0x28,
  esc: 0x29,
  escape: 0x29,
  backspace: 0x2a,
  bksp: 0x2a,
  tab: 0x2b,
  space: 0x2c,
  minus: 0x2d,
  equal: 0x2e,
  lbracket: 0x2f,
  rbracket: 0x30,
  backslash: 0x31,
  semicolon: 0x33,
  quote: 0x34,
  grave: 0x35,
  comma: 0x36,
  period: 0x37,
  slash: 0x38,
  capslock: 0x39,
  printscreen: 0x46,
  prtsc: 0x46,
  scrolllock: 0x47,
  pause: 0x48,
  insert: 0x49,
  home: 0x4a,
  pageup: 0x4b,
  pgup: 0x4b,
  delete: 0x4c,
  del: 0x4c,
  end: 0x4d,
  pagedown: 0x4e,
  pgdn: 0x4e,
  right: 0x4f,
  left: 0x50,
  down: 0x51,
  up: 0x52,
  numlock: 0x53,
  "kp/": 0x54,
  "kp*": 0x55,
  "kp-": 0x56,
  "kp+": 0x57,
  kpenter: 0x58,
  "kp.": 0x63,
};
for (let i = 0; i < 26; i++) KEY[String.fromCharCode(97 + i)] = 0x04 + i;
for (let i = 1; i <= 9; i++) KEY[String(i)] = 0x1e + i - 1;
KEY["0"] = 0x27;
for (let i = 1; i <= 12; i++) KEY[`f${i}`] = 0x3a + i - 1;
for (let i = 1; i <= 9; i++) KEY[`kp${i}`] = 0x59 + i - 1;
KEY["kp0"] = 0x62;

// unshifted punctuation and shifted symbols on a US layout
const CHAR_KEYS: Record<string, [number, boolean]> = {
  " ": [0x2c, false],
  "-": [0x2d, false],
  "=": [0x2e, false],
  "[": [0x2f, false],
  "]": [0x30, false],
  "\\": [0x31, false],
  ";": [0x33, false],
  "'": [0x34, false],
  "`": [0x35, false],
  ",": [0x36, false],
  ".": [0x37, false],
  "/": [0x38, false],
  "!": [0x1e, true],
  "@": [0x1f, true],
  "#": [0x20, true],
  $: [0x21, true],
  "%": [0x22, true],
  "^": [0x23, true],
  "&": [0x24, true],
  "*": [0x25, true],
  "(": [0x26, true],
  ")": [0x27, true],
  _: [0x2d, true],
  "+": [0x2e, true],
  "{": [0x2f, true],
  "}": [0x30, true],
  "|": [0x31, true],
  ":": [0x33, true],
  '"': [0x34, true],
  "~": [0x35, true],
  "<": [0x36, true],
  ">": [0x37, true],
  "?": [0x38, true],
  "\n": [0x28, false],
  "\t": [0x2b, false],
};

export type Report = Uint8Array;

export function report(mods: number, keys: number[] = []): Report {
  const r = new Uint8Array(8);
  r[0] = mods;
  keys.slice(0, 6).forEach((k, i) => (r[2 + i] = k));
  return r;
}

export const RELEASE = report(0);

export function reportHex(r: Report): string {
  return Buffer.from(r).toString("hex");
}

// Reports for typing one character: press, then release.
// Letters are sent unshifted: teletype always shows them upper case.
export function charReports(ch: string): Report[] {
  const lower = ch.toLowerCase();
  if (/^[a-z0-9]$/.test(lower)) return [report(0, [KEY[lower]]), RELEASE];
  const k = CHAR_KEYS[ch];
  if (!k) throw new Error(`cannot type character ${JSON.stringify(ch)}`);
  return [report(k[1] ? MOD.shift : 0, [k[0]]), RELEASE];
}

export function textReports(text: string): Report[] {
  return [...text].flatMap(charReports);
}

// Reports for a chord like "ctrl-shift-f1". CapsLock acts as a held key (this
// firmware treats it as ctrl), so it is pressed in its own report first.
export function chordReports(chord: string): Report[] {
  const parts = chord.toLowerCase().split(/[-+](?=.)/);
  const keyName = parts.pop()!;
  let mods = 0;
  let caps = false;
  for (const p of parts) {
    if (p === "capslock" || p === "caps") {
      caps = true;
      continue;
    }
    const m = MOD[(MOD_ALIASES[p] ?? p) as keyof typeof MOD];
    if (m === undefined) throw new Error(`unknown modifier ${JSON.stringify(p)} in ${JSON.stringify(chord)}`);
    mods |= m;
  }
  let code = KEY[keyName];
  if (code === undefined && keyName.length === 1 && CHAR_KEYS[keyName]) {
    code = CHAR_KEYS[keyName][0];
    if (CHAR_KEYS[keyName][1]) mods |= MOD.shift;
  }
  if (code === undefined) throw new Error(`unknown key ${JSON.stringify(keyName)} in ${JSON.stringify(chord)}`);
  if (caps) {
    const capsKey = KEY.capslock;
    return [report(mods, [capsKey]), report(mods, [capsKey, code]), report(mods, [capsKey]), RELEASE];
  }
  return [report(mods, [code]), RELEASE];
}

export const KEY_NAMES = Object.keys(KEY);
