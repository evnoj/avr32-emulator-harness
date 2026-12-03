#!/usr/bin/env python3
"""Differential testing: drives the native harness emulator and the AVR32
emulator with identical command scripts and reports every difference.

Runs where both binaries exist (the avr32-harness VM):
  diffrun.py --native /tmp/native-tt/emu --avr32 "/tmp/avr32emu/build/avr32emu -s teletype FW.elf" \
             --module teletype --out report.jsonl [--only NAME] [--list]

Discrepancies are logged, never corrected. Categories:
  value    a state/vars/log/leds value differs
  timing   a timestamp differs beyond tolerance (ms since boot)
  screen   a decoded screen line differs
  error    one side returned an error or an unsupported command
  crash    an emulator died
"""
import argparse
import json
import random
import subprocess
import sys
import time

GRID_POLL_MS = 20
KEY_SCAN_MS = 50
SCREEN_REFRESH_MS = 63
KEY_HOLD_MS = 50

# ---- HID keyboard reports (mirrors harness/src/keys.ts) ----------------------

KEY = {"enter": 0x28, "esc": 0x29, "backspace": 0x2A, "tab": 0x2B, "space": 0x2C, "minus": 0x2D, "equal": 0x2E,
       "lbracket": 0x2F, "rbracket": 0x30, "backslash": 0x31, "semicolon": 0x33, "quote": 0x34, "grave": 0x35,
       "comma": 0x36, "period": 0x37, "slash": 0x38, "capslock": 0x39, "insert": 0x49, "home": 0x4A, "pageup": 0x4B,
       "delete": 0x4C, "end": 0x4D, "pagedown": 0x4E, "right": 0x4F, "left": 0x50, "down": 0x51, "up": 0x52}
for i in range(26):
    KEY[chr(97 + i)] = 0x04 + i
for i in range(1, 10):
    KEY[str(i)] = 0x1E + i - 1
KEY["0"] = 0x27
for i in range(1, 13):
    KEY["f%d" % i] = 0x3A + i - 1
MOD = {"ctrl": 1, "shift": 2, "alt": 4, "win": 8}
CHAR_KEYS = {" ": (0x2C, False), "-": (0x2D, False), "=": (0x2E, False), "[": (0x2F, False), "]": (0x30, False),
             "\\": (0x31, False), ";": (0x33, False), "'": (0x34, False), "`": (0x35, False), ",": (0x36, False),
             ".": (0x37, False), "/": (0x38, False), "!": (0x1E, True), "@": (0x1F, True), "#": (0x20, True),
             "$": (0x21, True), "%": (0x22, True), "^": (0x23, True), "&": (0x24, True), "*": (0x25, True),
             "(": (0x26, True), ")": (0x27, True), "_": (0x2D, True), "+": (0x2E, True), "{": (0x2F, True),
             "}": (0x30, True), "|": (0x31, True), ":": (0x33, True), '"': (0x34, True), "~": (0x35, True),
             "<": (0x36, True), ">": (0x37, True), "?": (0x38, True), "\n": (0x28, False), "\t": (0x2B, False)}
RELEASE = "0000000000000000"


def report(mods, keys=()):
    r = [0] * 8
    r[0] = mods
    for i, k in enumerate(list(keys)[:6]):
        r[2 + i] = k
    return bytes(r).hex()


def char_reports(ch):
    lower = ch.lower()
    if lower.isalnum() and len(lower) == 1 and lower in KEY:
        return [report(0, [KEY[lower]]), RELEASE]
    code, shift = CHAR_KEYS[ch]
    return [report(MOD["shift"] if shift else 0, [code]), RELEASE]


def text_reports(text):
    return [r for ch in text for r in char_reports(ch)]


def chord_reports(chord):
    parts = chord.lower().split("-")
    name = parts.pop()
    mods = 0
    for p in parts:
        mods |= MOD[p]
    code = KEY.get(name)
    if code is None:
        code, shift = CHAR_KEYS[name]
        if shift:
            mods |= MOD["shift"]
    return [report(mods, [code]), RELEASE]


def keys_cmd(reports, hold=KEY_HOLD_MS):
    return "keys %d %s" % (hold, " ".join(reports))


def type_cmds(text, hold=KEY_HOLD_MS):
    reps = text_reports(text)
    return [keys_cmd(reps[i:i + 200], hold) for i in range(0, len(reps), 200)]


def command(line):
    return type_cmds(line + "\n") + ["advance %d" % SCREEN_REFRESH_MS]


def key(*chords):
    return [keys_cmd([r for c in chords for r in chord_reports(c)])]


def scene_hex(scripts, description="TEST SCENE"):
    parts = [description, ""]
    for name, lines in scripts.items():
        parts += ["#" + name] + list(lines) + [""]
    return "\n".join(parts).encode().hex()


# ---- emulator processes ------------------------------------------------------

STDERR_DIR = None   # set with --stderr-dir to keep each emulator's stderr


class Emu:
    def __init__(self, argv, name, scenario=""):
        self.name = name
        err = subprocess.DEVNULL
        if STDERR_DIR:
            err = open("%s/%s.%s.err" % (STDERR_DIR, scenario, name), "w")
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
                                  text=True, bufsize=1)

    def send(self, line):
        try:
            self.p.stdin.write(line + "\n")
            self.p.stdin.flush()
            out = self.p.stdout.readline()
        except (BrokenPipeError, OSError):
            return {"ok": False, "error": "crash"}
        if not out:
            return {"ok": False, "error": "crash"}
        try:
            return json.loads(out)
        except json.JSONDecodeError:
            return {"ok": False, "error": "bad json: " + out[:80]}

    def close(self):
        try:
            self.p.stdin.write("quit\n")
            self.p.stdin.flush()
        except OSError:
            pass
        try:
            self.p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.p.kill()


# ---- comparison ---------------------------------------------------------------

class Report:
    def __init__(self, path):
        self.f = open(path, "a")
        self.counts = {}

    def add(self, scenario, step, category, detail):
        rec = {"scenario": scenario, "step": step, "category": category, "detail": detail}
        self.f.write(json.dumps(rec) + "\n")
        self.f.flush()
        self.counts[category] = self.counts.get(category, 0) + 1


IGNORE_STATE = {"cycles", "insns", "irqs", "log_seq", "event_drops"}


def t_tolerance(elapsed_ms):
    # the AVR32 tick is 60e6/128/469 Hz: allow drift plus a little jitter
    return 2 + elapsed_ms * 0.004


class Comparator:
    def __init__(self, rep, scenario):
        self.rep = rep
        self.scenario = scenario
        self.t0 = {"native": None, "avr32": None}
        self.log_next = {"native": 0, "avr32": 0}

    def note(self, step, cat, detail):
        self.rep.add(self.scenario, step, cat, detail)

    def rel_t(self, side, t):
        return None if self.t0[side] is None else t - self.t0[side]

    def compare(self, step, cmd, a, b):
        """a = native response, b = avr32 response"""
        if a.get("ok") != b.get("ok"):
            self.note(step, "error", {"cmd": cmd, "native": a, "avr32": b})
            return
        if not a.get("ok"):
            return
        word = cmd.split()[0]
        if word == "state":
            self.compare_state(step, a, b)
        elif word == "log":
            self.compare_log(step, a, b)
        elif word == "screen_text":
            if a.get("lines") != b.get("lines"):
                self.note(step, "screen", {"native": a.get("lines"), "avr32": b.get("lines")})
        elif word in ("vars", "grid_leds", "arc_leds", "scene_dump", "ii_read", "ii_write", "info", "preset_dump"):
            ka = {k: v for k, v in a.items() if k != "ok"}
            kb = {k: v for k, v in b.items() if k != "ok"}
            if ka != kb:
                diff = {k: {"native": ka.get(k), "avr32": kb.get(k)} for k in set(ka) | set(kb) if ka.get(k) != kb.get(k)}
                self.note(step, "value", {"cmd": word, "diff": diff})
        elif word == "boot":
            pass

    def compare_state(self, step, a, b):
        if self.t0["native"] is None and a.get("booted"):
            self.t0["native"], self.t0["avr32"] = a["t"], b["t"]
        for k in set(a) | set(b):
            if k in IGNORE_STATE or k == "ok":
                continue
            if k == "t":
                ta, tb = self.rel_t("native", a["t"]), self.rel_t("avr32", b["t"])
                if ta is not None and abs(ta - tb) > t_tolerance(ta):
                    self.note(step, "timing", {"field": "t", "native": ta, "avr32": tb})
                continue
            if a.get(k) != b.get(k):
                self.note(step, "value", {"field": k, "native": a.get(k), "avr32": b.get(k)})

    def compare_log(self, step, a, b):
        ea, eb = a.get("entries", []), b.get("entries", [])

        def key_of(e):
            return (e["type"], e.get("ch"), e.get("value"), e.get("addr"), e.get("data"))

        ka, kb = [key_of(e) for e in ea], [key_of(e) for e in eb]
        if ka != kb:
            # show the first divergence with context
            i = 0
            while i < min(len(ka), len(kb)) and ka[i] == kb[i]:
                i += 1
            self.note(step, "value", {"field": "log", "count": [len(ka), len(kb)], "first_diff_at": i,
                                      "native": ka[i:i + 6], "avr32": kb[i:i + 6]})
            return
        worst = None
        for x, y in zip(ea, eb):
            tx, ty = self.rel_t("native", x["t"]), self.rel_t("avr32", y["t"])
            if tx is None:
                continue
            d = abs(tx - ty) - t_tolerance(tx)
            if d > 0 and (worst is None or d > worst[0]):
                worst = (d, x, tx, ty)
        if worst:
            self.note(step, "timing", {"field": "log", "entry": key_of(worst[1]), "native_t": worst[2], "avr32_t": worst[3],
                                       "entries": len(ea)})


DUMP = None   # --dump FILE: every response from both sides, in full


def run_scenario(name, steps, native_argv, avr32_argv, rep, verbose=False):
    na, av = Emu(native_argv, "native", name), Emu(avr32_argv, "avr32", name)
    cmp_ = Comparator(rep, name)
    start = time.time()
    try:
        for i, cmd in enumerate(steps):
            a = na.send(cmd)
            b = av.send(cmd)
            if DUMP:
                DUMP.write(json.dumps({"scenario": name, "step": i, "cmd": cmd, "native": a, "avr32": b}) + "\n")
            if verbose:
                print("  %-60s %s | %s" % (cmd[:60], json.dumps(a)[:50], json.dumps(b)[:50]))
            cmp_.compare(i, cmd, a, b)
            if a.get("error") == "crash" or b.get("error") == "crash":
                rep.add(name, i, "crash", {"cmd": cmd, "native": a, "avr32": b})
                break
    finally:
        na.close()
        av.close()
    return time.time() - start


# ---- scenario library ---------------------------------------------------------

def tt_base(scene=None, pre=()):
    steps = list(pre)
    if scene is not None:
        steps.append("scene_load 0 " + scene)
    steps += ["boot", "state"]
    return steps


def checkpoint():
    return ["state", "vars", "screen_text", "log 0 100000"]


TT_BINOPS = ["+", "-", "*", "/", "%", "MIN", "MAX", "LIM", "WRAP", "AVG", "RSH", "LSH", "|", "&", "^", "EQ", "NE", "GT",
             "LT", "GTE", "LTE", "AND", "OR", "XOR", "JI", "QT", "N", "V", "VV", "EXP", "ABS", "SGN", "~", "!", "EZ", "NZ",
             "BSET", "BCLR", "BGET", "BTOG", "RSH", "LSH", "ER", "SCALE", "SCL", "TOSS", "SIN", "COS"]


def teletype_scenarios():
    S = {}
    S["tt_boot_screen"] = tt_base() + ["advance 100"] + checkpoint()
    S["tt_cv_tr_basic"] = tt_base() + sum((command(c) for c in ["CV 1 V 5", "CV 2 N 12", "CV 4 VV 250", "TR 1 1", "TR 3 1",
                                                                  "TR 3 0", "CV 3 16383"]), []) + checkpoint()
    S["tt_variables"] = tt_base() + sum((command(c) for c in ["A 1", "B -2", "C 300", "D 4000", "X -32768", "Y 32767",
                                                                "Z 7", "T 9", "O 3", "DRUNK 5", "FLIP 1", "SEED 42",
                                                                "J 11", "K -12", "I 2"]), []) + checkpoint()
    ops = ["A + 3 4", "A - 3 10", "A * 7 -6", "A / 17 5", "A / 17 -5", "A % 17 5", "A % -17 5", "A MIN 3 9", "A MAX 3 9",
           "A LIM 15 0 10", "A WRAP 15 0 10", "A WRAP -3 0 10", "A AVG 3 8", "A RSH 1024 3", "A LSH 3 5", "A | 12 3",
           "A & 12 4", "A ^ 12 4", "A EQ 3 3", "A NE 3 3", "A GT 4 3", "A LT 4 3", "A GTE 4 4", "A LTE 5 4", "A AND 1 0",
           "A OR 0 2", "A XOR 1 1", "A ~ 5", "A ! 0", "A EZ 0", "A NZ 0", "A BSET 0 3", "A BCLR 15 0", "A BGET 10 1",
           "A BTOG 10 1", "A ABS -9", "A SGN -9", "A N 12", "A V 3", "A VV 250", "A QT 1234 100", "A JI 3 2", "A EXP 100",
           "A SCALE 0 100 0 1000 37", "A ER 3 8 5", "A SIN 1000", "A COS 2000", "A / 5 0", "A % 5 0", "A * 30000 30000",
           "A + 32767 1", "A - -32768 1", "A RSH -16 2", "A LSH 1 20", "A LIM 5 10 0", "A WRAP 5 10 0", "A QT 7 0"]
    steps = tt_base()
    for i, op in enumerate(ops):
        steps += command(op) + ["vars"]
    S["tt_math_ops"] = steps + checkpoint()
    S["tt_patterns"] = tt_base() + sum((command(c) for c in [
        "P.N 0", "P.L 8", "P 0 100", "P 1 200", "P 7 -5", "P.PUSH 9", "P.NEXT", "P.NEXT", "P.PREV", "P.HERE 55",
        "P.I 3", "P.START 2", "P.END 6", "P.WRAP 0", "P.INS 2 77", "P.RM 0", "P.N 1", "P.L 4", "PN 1 0 11", "PN.NEXT 1",
        "P.MIN", "P.MAX", "A P.MIN", "B P.MAX", "P.ROT 1", "P.SHUF", "P.REV", "P.N 2", "P 63 4", "P.L 64", "P.I 63",
        "P.NEXT", "P.NEXT"]), []) + checkpoint()
    S["tt_tr_time_pulses"] = tt_base() + sum((command(c) for c in ["TR.TIME 1 10", "TR.TIME 2 25", "TR.TIME 3 100",
                                                                     "TR.TIME 4 1", "TR.P 1", "TR.P 2", "TR.P 3", "TR.P 4"]),
                                               []) + ["advance 200"] + checkpoint() + sum((command(c) for c in
                                               ["TR.TOG 1", "TR.TOG 1", "TR.TOG 2", "TR.POL 3 0", "TR.P 3", "TR 4 1", "TR.P 4"]), []) + [
        "advance 150"] + checkpoint()
    S["tt_cv_slew"] = tt_base() + sum((command(c) for c in ["CV.SLEW 1 100", "CV.SLEW 2 500", "CV.SLEW 3 20", "CV.SLEW 4 0",
                                                              "CV 1 V 10", "CV 2 V 10", "CV 3 V 5", "CV 4 V 2"]), []) + [
        "advance 50", "state", "advance 100", "state", "advance 400", "state", "log 0 100000", "vars"] + sum(
        (command(c) for c in ["CV.OFF 1 V 1", "CV 1 V 0", "CV.SET 2 V 1"]), []) + ["advance 300"] + checkpoint()
    S["tt_delays"] = tt_base() + sum((command(c) for c in ["DEL 20: TR 1 1", "DEL 40: TR 1 0", "DEL 100: CV 1 V 1",
                                                             "DEL.R 3 30: TR.P 2", "DEL.X 4 25: TR.P 3", "DEL.CLR",
                                                             "DEL 10: TR.P 4"]), []) + ["advance 300"] + checkpoint()
    S["tt_metro"] = tt_base(scene_hex({"M": ["TR.P 1", "A + A 1"], "I": ["M 100", "M.ACT 1"]})) + ["advance 1050"] + checkpoint() + \
        command("M 37") + ["advance 500"] + checkpoint() + command("M.ACT 0") + ["advance 300"] + checkpoint()
    S["tt_scripts_triggers"] = tt_base(scene_hex({"1": ["TR.P 1", "A + A 1"], "2": ["CV 1 N A"], "3": ["TR.TOG 3"],
                                                   "4": ["X RAND 100"], "5": ["SCRIPT 1"], "6": ["IF GT A 2: TR 2 1"],
                                                   "7": ["P.NEXT", "CV 2 P.HERE"], "8": ["TR.P 4", "DEL 30: TR.P 4"],
                                                   "I": ["P.L 4", "P 0 1000", "P 1 2000", "P 2 3000", "P 3 4000"]})) + [
        "advance 10"] + sum((["tr_in %d 1" % n, "advance 10", "tr_in %d 0" % n, "advance 40"] for n in [1, 2, 3, 5, 6, 7, 7, 8, 1, 1, 6]), []) + [
        "advance 100"] + checkpoint()
    S["tt_script_polarity_mutes"] = tt_base(scene_hex({"1": ["A + A 1"], "2": ["B + B 1"]})) + sum((command(c) for c in
        ["SCRIPT.POL 1 2", "MUTE 2 1"]), []) + sum((["tr_in %d 1" % n, "advance 10", "tr_in %d 0" % n, "advance 40"] for n in
        [1, 2, 1, 2]), []) + checkpoint()
    S["tt_in_param"] = tt_base() + ["adc 0 2048", "adc 1 4095", "advance 70"] + sum((command(c) for c in ["A IN", "B PARAM"]), []) + [
        "adc 0 0", "adc 1 100", "advance 70"] + sum((command(c) for c in ["C IN", "D PARAM"]), []) + checkpoint()
    S["tt_ii_leader"] = tt_base() + ["ii_response 104 4 1234", "ii_response 104 5 ff00", "ii_response 96 0 0007"] + sum(
        (command(c) for c in ["X TI.IN 1", "Y TI.IN 2", "TO.TR 1 1", "TO.CV 1 V 2", "JF.TR 1 1", "TI.PRM.INIT", "Z TI.PARAM 1"]), []) + checkpoint()
    S["tt_scene_roundtrip"] = tt_base(scene_hex({"1": ["A 1", "B 2"], "M": ["TR.P 1"], "I": ["X 42", "P.L 3", "P 0 7"]},
                                                 "ROUND TRIP")) + ["scene_dump 0", "scene_dump live", "advance 100", "scene_dump live"] + checkpoint()
    S["tt_edit_mode_keys"] = tt_base() + key("tab") + ["advance 70", "screen_text", "state"] + type_cmds("TR.P 1\n") + [
        "advance 70", "screen_text"] + key("down") + ["advance 70"] + type_cmds("A 5\n") + ["advance 70", "screen_text"] + key(
        "tab") + ["advance 70", "screen_text", "state"] + key("alt-m") + ["advance 70", "screen_text", "state"] + key("tab") + [
        "advance 70", "screen_text"] + key("alt-p") + ["advance 70", "screen_text", "state"] + key("tab") + ["advance 70"] + checkpoint()
    S["tt_line_editing"] = tt_base() + type_cmds("CV 1 V 7") + ["advance 70", "screen_text"] + key("backspace", "backspace") + [
        "advance 70", "screen_text"] + type_cmds("3\n") + ["advance 70", "screen_text", "state"] + key("up") + ["advance 70", "screen_text"] + key(
        "left", "left", "left", "backspace") + ["advance 70", "screen_text"] + type_cmds("2") + ["advance 70", "screen_text"] + key("enter") + [
        "advance 70"] + checkpoint()
    S["tt_help_and_history"] = tt_base() + key("alt-h") + ["advance 70", "screen_text"] + key("down", "down", "pagedown") + [
        "advance 70", "screen_text"] + key("alt-h") + ["advance 70", "screen_text"] + sum((command(c) for c in ["A 1", "B 2", "C 3"]), []) + key(
        "up") + ["advance 70", "screen_text"] + key("up", "up") + ["advance 70", "screen_text"] + key("down") + ["advance 70", "screen_text", "state"]
    S["tt_unknown_and_errors"] = tt_base() + sum((command(c) for c in ["FOO", "CV 9 1", "TR.P", "A", "P.L", "", "   ", "CV 1",
                                                                         "1 2 3", "IF: A 1", "A + 1", "PN 9 9 9", "SCRIPT 9",
                                                                         "L 1 4: TR.P I", "L 4 1: A + A 1"]), []) + ["advance 50"] + checkpoint()
    S["tt_loops_ifs"] = tt_base() + sum((command(c) for c in ["L 1 4: TR.P I", "L 1 4: CV I V I", "L 0 7: P I * I 10",
                                                                "IF 1: A 11", "IF 0: A 12", "ELIF 1: B 1", "ELSE: C 2",
                                                                "IF 0: A 13", "ELSE: A 14", "PROB 100: D 5", "PROB 0: D 6",
                                                                "EVERY 2: X + X 1", "EVERY 2: X + X 1", "EVERY 2: X + X 1",
                                                                "SKIP 2: Y + Y 1", "SKIP 2: Y + Y 1", "OTHER: Z 9", "W GT A 0: A - A 1"]), []) + [
        "advance 100"] + checkpoint()
    S["tt_random_vars_ops"] = None   # generated below
    S["tt_long_run_metro"] = tt_base(scene_hex({"M": ["TR.P 1", "CV 1 N A", "A WRAP + A 1 0 24"], "I": ["M 20", "TR.TIME 1 5"]})) + [
        "advance 5000"] + checkpoint()
    S["tt_front_button"] = tt_base() + ["button front 1", "advance 50", "button front 0", "advance 70", "screen_text", "state",
                                        "button front 1", "advance 1200", "state", "screen_text", "button front 0", "advance 100",
                                        "screen_text", "state"] + checkpoint()
    S["tt_scene_select_slots"] = tt_base(scene_hex({"I": ["A 7"]}), pre=["scene_select 0"]) + ["scene_dump 0", "scene_dump 1"] + checkpoint()
    S["tt_q_stack_ops"] = tt_base() + sum((command(c) for c in ["Q 5", "Q 6", "Q 7", "A Q", "B Q.N", "Q.N 3", "C Q.AVG", "Q 10",
                                                                  "D Q.AVG", "O.MIN 2", "O.MAX 5", "O.INC 2", "X O", "Y O", "Z O",
                                                                  "DRUNK.MIN 0", "DRUNK.MAX 3", "DRUNK.WRAP 1"]), []) + checkpoint()
    S["tt_cv_scales_notes"] = tt_base() + sum((command(c) for c in ["CV 1 N 0", "CV 2 N 60", "CV 3 N -12", "CV 4 N 127",
                                                                       "CV.OFF 2 N 1", "CV 2 N 0", "N.S 1 2 0", "A N.S 1 2 0",
                                                                       "N.B 2 5", "B N.B 2 5", "N.C 1 3 4", "C N.C 1 3 4",
                                                                       "CV 1 N.S 1 2 0", "CV 2 VV 1250", "CV 3 V 10", "CV 4 V -1"]), []) + ["advance 20"] + checkpoint()

    # randomized assignment/op sequences, seeded so runs are reproducible
    rng = random.Random(1234)
    for n in range(8):
        steps = tt_base()
        vars_ = ["A", "B", "C", "D", "X", "Y", "Z", "T", "O"]
        for _ in range(25):
            v = rng.choice(vars_)
            op = rng.choice(["+", "-", "*", "/", "%", "MIN", "MAX", "LIM", "WRAP", "RSH", "LSH", "|", "&", "^", "EQ", "GT", "LT", "AVG", "QT"])
            a = rng.choice(vars_ + [str(rng.randint(-40000, 40000)), str(rng.randint(-20, 20))])
            b = rng.choice(vars_ + [str(rng.randint(-40000, 40000)), str(rng.randint(-20, 20))])
            if op in ("LIM", "WRAP"):
                steps += command("%s %s %s %s %s" % (v, op, a, b, rng.choice(vars_)))
            else:
                steps += command("%s %s %s %s" % (v, op, a, b))
            if rng.random() < 0.3:
                steps += command("CV %d %s" % (rng.randint(1, 4), rng.choice(vars_)))
            if rng.random() < 0.2:
                steps += command("TR %d %s" % (rng.randint(1, 4), rng.choice(["0", "1", rng.choice(vars_)])))
        S["tt_random_ops_%d" % n] = steps + checkpoint()
    del S["tt_random_vars_ops"]
    return S


def ans_base(grid=None, arc=None):
    steps = ["boot", "state", "advance 100"]
    if grid:
        steps += ["grid_connect %d %d" % grid, "advance 100", "state", "grid_leds"]
    if arc:
        steps += ["arc_connect %d" % arc, "advance 100", "state", "arc_leds"]
    return steps


def grid_press(x, y, hold=50):
    return ["grid_key %d %d 1" % (x, y), "advance %d" % max(hold, GRID_POLL_MS + 1), "grid_key %d %d 0" % (x, y),
            "advance %d" % (GRID_POLL_MS + 1)]


def press_button(name, hold=2 * KEY_SCAN_MS):
    return ["button %s 1" % name, "advance %d" % hold, "button %s 0" % name, "advance %d" % (2 * KEY_SCAN_MS)]


def ans_checkpoint(grid=True, arc=False):
    c = ["state", "log 0 100000"]
    if grid:
        c.append("grid_leds")
    if arc:
        c.append("arc_leds")
    return c


def ansible_scenarios():
    S = {}
    S["ans_boot"] = ["boot", "state", "advance 500"] + ans_checkpoint(False)
    S["ans_grid_connect_kria"] = ans_base(grid=(16, 8)) + ["advance 500"] + ans_checkpoint()
    S["ans_kria_play"] = ans_base(grid=(16, 8)) + grid_press(0, 0) + grid_press(3, 0) + grid_press(7, 1) + ["advance 2000"] + ans_checkpoint()
    S["ans_kria_pages"] = ans_base(grid=(16, 8))
    for x in range(16):
        S["ans_kria_pages"] += grid_press(x, 6) + ["grid_leds"]
    S["ans_kria_pages"] += ["advance 500"] + ans_checkpoint()
    S["ans_kria_bottom_row"] = ans_base(grid=(16, 8))
    for x in range(16):
        S["ans_kria_bottom_row"] += grid_press(x, 7) + ["grid_leds", "state"]
    S["ans_kria_bottom_row"] += ["advance 1000"] + ans_checkpoint()
    S["ans_app_switch_keys"] = ans_base(grid=(16, 8)) + press_button("key1") + ["state", "grid_leds"] + press_button("key1") + [
        "state", "grid_leds"] + press_button("key2") + ["state", "grid_leds"] + press_button("key2") + ["state", "grid_leds"] + [
        "advance 1000"] + ans_checkpoint()
    S["ans_front_long_tt"] = ans_base(grid=(16, 8)) + ["button front 1", "advance %d" % (8 * KEY_SCAN_MS + 2 * KEY_SCAN_MS), "button front 0",
                                                        "advance 100", "state", "grid_leds"] + press_button("front") + ["state", "grid_leds"] + ans_checkpoint()
    S["ans_arc_levels"] = ans_base(arc=4) + ["arc_turn 0 10", "advance 60", "arc_turn 1 -20", "advance 60", "arc_turn 2 64", "advance 60",
                                             "arc_turn 3 -3", "advance 300"] + ans_checkpoint(False, True) + press_button("key1") + [
        "arc_turn 0 30", "advance 500"] + ans_checkpoint(False, True) + press_button("key2") + ["advance 500"] + ans_checkpoint(False, True)
    S["ans_arc_cycles"] = ans_base(arc=4) + press_button("key1") + ["state", "arc_leds", "arc_turn 0 40", "advance 1000"] + ans_checkpoint(False, True) + [
        "tr_in 1 1", "advance 10", "tr_in 1 0", "advance 500"] + ans_checkpoint(False, True)
    S["ans_tr_in_clock"] = ans_base(grid=(16, 8)) + grid_press(0, 0) + ["patch 1 1", "advance 100"] + sum(
        (["tr_in 1 1", "advance 10", "tr_in 1 0", "advance 240"] for _ in range(8)), []) + ans_checkpoint() + ["patch 1 0", "advance 500"] + ans_checkpoint()
    S["ans_tr_in2_reset"] = ans_base(grid=(16, 8)) + grid_press(0, 0) + ["advance 700", "tr_in 2 1", "advance 10", "tr_in 2 0", "advance 700"] + ans_checkpoint()
    S["ans_ii_follower_tt"] = ["boot", "state", "advance 100", "ii_write 32 010001", "advance 20", "state", "ii_write 32 010101", "advance 20",
                               "ii_write 32 06000800", "advance 20", "ii_write 32 06011000", "advance 20", "state", "log 0 1000",
                               "ii_write 32 8100", "ii_read 32 2", "ii_write 32 8600", "ii_read 32 2", "ii_write 32 030200", "advance 200",
                               "ii_write 32 040300f0", "ii_write 32 030300", "advance 300", "ii_write 32 070001f4", "ii_write 32 06000000",
                               "advance 600"] + ans_checkpoint(False)
    S["ans_ii_follower_kria"] = ans_base(grid=(16, 8)) + ["state", "ii_write 40 00", "ii_read 40 1", "ii_write 40 0101", "ii_read 40 2"] + ans_checkpoint()
    S["ans_disconnect_reconnect"] = ans_base(grid=(16, 8)) + grid_press(0, 0) + ["advance 500", "monome_disconnect", "advance 300", "state",
                                                                                 "grid_connect 16 8", "advance 500"] + ans_checkpoint() + [
        "monome_disconnect", "advance 100", "arc_connect 4", "advance 500", "state", "arc_leds"]
    S["ans_grid_8x8_16x16"] = ["boot", "state", "advance 100", "grid_connect 8 8", "advance 500", "state", "grid_leds", "monome_disconnect", "advance 200",
                               "grid_connect 16 16", "advance 500", "state", "grid_leds"] + grid_press(0, 0) + ["advance 1000"] + ans_checkpoint()
    S["ans_mp"] = ans_base(grid=(16, 8)) + press_button("key1") + ["state"] + grid_press(0, 0) + grid_press(5, 3) + grid_press(15, 7) + [
        "advance 2000"] + ans_checkpoint()
    S["ans_es"] = ans_base(grid=(16, 8)) + press_button("key1") + press_button("key1") + ["state"] + grid_press(3, 3) + grid_press(4, 4) + [
        "advance 500"] + grid_press(0, 0) + ["advance 1500"] + ans_checkpoint()
    rng = random.Random(99)
    for n in range(8):
        steps = ans_base(grid=(16, 8))
        for _ in range(30):
            r = rng.random()
            if r < 0.6:
                steps += grid_press(rng.randrange(16), rng.randrange(8), hold=rng.choice([30, 50, 120]))
            elif r < 0.75:
                steps += ["advance %d" % rng.choice([50, 200, 700])]
            elif r < 0.85:
                steps += ["tr_in 1 1", "advance 10", "tr_in 1 0", "advance 20"]
            elif r < 0.92:
                x, y = rng.randrange(16), rng.randrange(8)
                steps += ["grid_key %d %d 1" % (x, y)] + grid_press(rng.randrange(16), rng.randrange(8)) + ["grid_key %d %d 0" % (x, y), "advance 25"]
            else:
                steps += press_button(rng.choice(["key1", "key2"]))
            steps += ["grid_leds"]
        S["ans_random_grid_%d" % n] = steps + ["advance 1000"] + ans_checkpoint()
    return S


# ---- batch 2: generated from the firmware's own tables ------------------------

import glob
import os
import re

RANDOM_OPS = {"RAND", "RRAND", "TOSS", "DRUNK", "PROB", "P.RND", "PN.RND", "P.SHUF", "PN.SHUF", "SEED", "R", "R.MIN", "R.MAX",
              "RAND.SEED", "RAND.SD", "DRUNK.MIN", "DRUNK.MAX", "DRUNK.WRAP", "P.SHUFFLE", "PN.SHUFFLE", "SYM.RAND"}
# ops that stop or reboot the device, wait, or need USB
SKIP_OPS = {"KILL", "SCENE", "SCENE.G", "SCENE.P", "INIT", "INIT.SCENE", "INIT.DATA", "INIT.SCRIPT", "INIT.SCRIPT.ALL",
            "INIT.P", "INIT.P.ALL", "INIT.CV", "INIT.CV.ALL", "INIT.TR", "INIT.TR.ALL", "INIT.TIME", "CALIB", "CALIB.RESET",
            "CALIB.CV", "CALIB.IN", "CALIB.PARAM", "DEVICE.FLIP", "LIVE.OFF", "LIVE.VARS", "LIVE.GRID", "LIVE.DASH",
            "PRINT", "G.RST", "BREAK", "BRK", "SCRIPT", "$", "DEL.CLR", "STACK.CLR", "I2M.PANIC"}


def load_ops(ops_dir):
    """[(file, name, prototype, prototype_set)] from the teletype docs"""
    ops = []
    for f in sorted(glob.glob(os.path.join(ops_dir, "*.toml"))):
        cur = None
        for line in open(f, encoding="utf-8", errors="replace"):
            m = re.match(r'^\[(.+)\]\s*$', line)
            if m:
                name = m.group(1).strip().strip('"')
                cur = [os.path.basename(f)[:-5], name, "", ""]
                ops.append(cur)
                continue
            if cur is None:
                continue
            m = re.match(r'^prototype\s*=\s*"([^"]*)"', line)
            if m:
                cur[2] = m.group(1)
            m = re.match(r'^prototype_set\s*=\s*"([^"]*)"', line)
            if m:
                cur[3] = m.group(1)
    return ops


def sample_args(name, proto, variant):
    """plausible arguments for a prototype like 'TR.TIME x y'"""
    toks = proto.split()
    if not toks or toks[0] != name:
        return None
    args = toks[1:]
    out = []
    for i, a in enumerate(args):
        if i == 0 and re.match(r'^(CV|TR|P|PN|N|SCRIPT|MUTE|G\.|TO\.|TI\.|JF|ER301|WS|W/|DISTING|CROW|SC|ANS|KR|MP|ES|LV|CY|MID|I2M|FADER|FD|MATHS|XY|MOD|CHAOS)', name):
            out.append(str(1 if variant == 0 else 2))
        elif a.lower() in ("x", "a"):
            out.append(str(5 if variant == 0 else -3))
        elif a.lower() in ("y", "b"):
            out.append(str(2 if variant == 0 else 10))
        else:
            out.append(str(1 if variant == 0 else 7))
    return out


def ops_scenarios(ops_dir):
    S = {}
    ops = load_ops(ops_dir)
    if not ops:
        return S
    by_file = {}
    for f, name, proto, proto_set in ops:
        by_file.setdefault(f, []).append((name, proto, proto_set))
    for f, lst in by_file.items():
        steps = tt_base()
        rnd = []
        n = 0
        # ii followers answer reads with canned bytes on any address the ops use
        for addr in (0x20, 0x21, 0x30, 0x31, 0x38, 0x60, 0x61, 0x66, 0x68, 0x69, 0x70, 0x71, 0x72, 0x73, 0x40, 0x41):
            for cmd in range(0, 32):
                pass
        for name, proto, proto_set in lst:
            if name in SKIP_OPS or name.startswith("INIT") or name.startswith("CALIB"):
                continue
            target = rnd if (name in RANDOM_OPS or "RND" in name or "SHUF" in name or "RAND" in name) else steps
            for variant in (0, 1):
                if proto:
                    a = sample_args(name, proto, variant)
                    if a is not None:
                        target.extend(command("A %s %s" % (name, " ".join(a))).__iter__() if False else command(("X %s %s" % (name, " ".join(a))).strip()))
                        target.append("vars")
                if proto_set:
                    a = sample_args(name, proto_set, variant)
                    if a is not None:
                        target.extend(command((name + " " + " ".join(a)).strip()))
                        target.append("vars")
                        n += 1
            target.append("state")
        S["ops_" + f] = steps + ["advance 200"] + checkpoint()
        if len(rnd) > 0:
            S["ops_random_" + f] = tt_base() + rnd + checkpoint()
    return S


KEY_CORPUS = {
    "global": ["tab", "tab", "tab", "esc", "esc", "alt-esc", "esc", "win-esc", "alt-h", "alt-h", "f1", "f2", "f8", "f9", "f10",
               "alt-f1", "tab", "alt-f9", "tab", "alt-f10", "tab", "ctrl-f1", "ctrl-f1", "ctrl-f9", "ctrl-f9", "f11", "f12"],
    "live": ["grave", "grave", "shift-d", "shift-d", "alt-g", "alt-g", "lbracket", "tab", "tab", "tab", "rbracket", "tab", "tab", "tab",
             "up", "up", "down", "ctrl-p", "ctrl-n", "alt-slash", "alt-backslash", "alt-up", "alt-down", "alt-left", "alt-right",
             "alt-shift-up", "alt-space"],
    "edit_text": ["left", "ctrl-h", "right", "ctrl-l", "ctrl-f", "ctrl-left", "ctrl-b", "alt-b", "ctrl-right", "ctrl-w", "alt-f",
                  "home", "ctrl-a", "end", "ctrl-e", "backspace", "delete", "ctrl-d", "shift-backspace", "ctrl-u", "shift-delete",
                  "alt-backspace", "ctrl-backspace", "alt-d", "ctrl-x", "alt-x", "ctrl-c", "alt-c", "ctrl-v", "alt-v"],
    "edit_mode": ["down", "ctrl-n", "ctrl-j", "up", "ctrl-p", "ctrl-k", "lbracket", "rbracket", "enter", "shift-enter", "alt-slash",
                  "ctrl-slash", "shift-up", "shift-down", "alt-delete", "alt-up", "alt-down", "ctrl-z"],
    "tracker": ["down", "j", "alt-down", "ctrl-j", "up", "k", "alt-up", "ctrl-k", "left", "h", "alt-left", "ctrl-h", "right", "l",
                "alt-right", "ctrl-l", "lbracket", "rbracket", "alt-lbracket", "alt-rbracket", "ctrl-lbracket", "ctrl-rbracket",
                "shift-lbracket", "shift-rbracket", "alt-1", "alt-0", "shift-alt-1", "backspace", "shift-backspace", "enter",
                "shift-enter", "alt-x", "alt-c", "alt-v", "shift-alt-v", "shift-l", "alt-l", "shift-s", "alt-s", "shift-e", "alt-e",
                "minus", "space", "1", "2", "3", "shift-2", "f12"],
    "preset_read": ["esc", "down", "ctrl-n", "up", "ctrl-p", "left", "lbracket", "right", "rbracket", "enter"],
    "preset_write": ["alt-esc", "down", "ctrl-n", "up", "ctrl-p", "lbracket", "rbracket", "enter", "shift-enter", "alt-enter", "esc"],
    "help": ["alt-h", "down", "ctrl-n", "up", "ctrl-p", "left", "lbracket", "right", "rbracket", "ctrl-f", "ctrl-s", "ctrl-r", "alt-h"],
}


def keyboard_scenarios():
    S = {}
    for mode, chords in KEY_CORPUS.items():
        steps = tt_base(scene_hex({"1": ["A 1", "TR.P 1"], "2": ["B 2"], "M": ["C + C 1"], "I": ["P.L 8", "P 0 5", "P 1 6", "P.N 1", "P 2 9"]}))
        steps += ["advance 100"]
        if mode == "edit_text":
            steps += type_cmds("CV 1 N 12 HELLO WORLD") + ["advance 70"]
        if mode == "edit_mode":
            steps += key("tab") + ["advance 70"]
        if mode == "tracker":
            steps += key("tab", "tab") + ["advance 70"]
        for c in chords:
            steps += key(c) + ["advance 70", "screen_text", "state"]
            if mode in ("edit_text", "edit_mode", "tracker"):
                steps += ["vars"]
        S["keys_" + mode] = steps + checkpoint()
    return S


def random_scene_scenarios():
    S = {}
    rng = random.Random(777)
    vocab = ["CV {cv} N {n}", "CV {cv} V {v}", "TR {tr} {b}", "TR.P {tr}", "TR.TOG {tr}", "TR.TIME {tr} {ms}", "CV.SLEW {cv} {ms}",
             "A + A {n}", "B - B {n}", "C * C 2", "D MIN D {n}", "X WRAP + X 1 0 12", "Y LIM Y 0 100", "Z % Z 7",
             "P.NEXT", "P.PREV", "P {i} {n}", "P.N {pn}", "P.L {len}", "CV {cv} N P.HERE", "IF GT A {n}: TR.P {tr}",
             "IF EZ B: A {n}", "L 1 4: CV I N I", "DEL {ms}: TR.P {tr}", "DEL {ms}: CV {cv} V {v}", "M {m}", "M.ACT 1",
             "SCRIPT {s}", "EVERY 2: TR.P {tr}", "SKIP 3: A + A 1", "O.INC 2", "A O", "Q A", "B Q.AVG", "CV.OFF {cv} V 1",
             "N.B {n} {n}", "A N.B 1 3", "J + J 1", "K - K 2", "CV {cv} N J"]

    def fill(t):
        return t.format(cv=rng.randint(1, 4), n=rng.randint(-12, 24), v=rng.randint(0, 10), tr=rng.randint(1, 4), b=rng.randint(0, 1),
                        ms=rng.choice([5, 10, 25, 50, 100]), i=rng.randint(0, 15), pn=rng.randint(0, 3), len=rng.randint(1, 16),
                        m=rng.choice([50, 100, 250]), s=rng.randint(1, 8))

    for n in range(10):
        scripts = {}
        for name in ["1", "2", "3", "4", "5", "6", "7", "8", "M", "I"]:
            scripts[name] = [fill(rng.choice(vocab)) for _ in range(rng.randint(1, 4))]
        steps = tt_base(scene_hex(scripts, "RANDOM %d" % n)) + ["advance 300"] + checkpoint()
        for _ in range(12):
            t = rng.randint(1, 8)
            steps += ["tr_in %d 1" % t, "advance %d" % rng.choice([5, 10, 30]), "tr_in %d 0" % t, "advance %d" % rng.choice([20, 60, 150])]
        steps += ["advance 1000"] + checkpoint() + ["scene_dump live"]
        S["random_scene_%d" % n] = steps
    return S


def stress_scenarios():
    S = {}
    S["stress_fast_metro"] = tt_base(scene_hex({"M": ["TR.P 1", "TR.P 2", "CV 1 N A", "A WRAP + A 1 0 36", "L 1 4: CV I V I",
                                                       "P.NEXT", "CV 3 P.HERE"], "I": ["M 10", "TR.TIME 1 3", "TR.TIME 2 4", "P.L 16"]})) + [
        "advance 10000"] + checkpoint()
    S["stress_delays_storm"] = tt_base(scene_hex({"1": ["L 1 16: DEL * I 7: TR.P 1", "L 1 16: DEL * I 11: CV 1 N I"],
                                                   "M": ["SCRIPT 1"], "I": ["M 200", "TR.TIME 1 2"]})) + ["advance 5000"] + checkpoint()
    S["stress_slew_all"] = tt_base() + sum((command(c) for c in ["CV.SLEW 1 1000", "CV.SLEW 2 1000", "CV.SLEW 3 1000", "CV.SLEW 4 1000",
                                                                  "CV 1 V 10", "CV 2 V 10", "CV 3 V 10", "CV 4 V 10"]), []) + [
        "advance 1200", "log 0 100000", "state"]
    return S


def kria_targeted_scenarios():
    S = {}
    # bottom row: tracks 0-3, params 5-8 (trig/note/oct/dur), mods 10-12, scale 14, pattern 15
    for page, px in [("trig", 5), ("note", 6), ("oct", 7), ("dur", 8)]:
        steps = ans_base(grid=(16, 8)) + grid_press(px, 7) + ["grid_leds"]
        for x in range(0, 16, 3):
            steps += grid_press(x, 2 + (x % 4)) + ["grid_leds"]
        steps += grid_press(px, 7) + ["grid_leds"] + grid_press(px, 7) + grid_press(0, 0) + ["advance 2000"] + ans_checkpoint()
        S["kria_page_" + page] = steps
    steps = ans_base(grid=(16, 8))
    for tr in range(4):
        steps += grid_press(tr, 7) + ["grid_leds"] + grid_press(tr + 2, 3) + ["grid_leds"]
    S["kria_tracks"] = steps + ["advance 1500"] + ans_checkpoint()
    S["kria_scale_pattern"] = ans_base(grid=(16, 8)) + grid_press(14, 7) + ["grid_leds"] + grid_press(3, 6) + grid_press(8, 1) + [
        "grid_leds"] + grid_press(15, 7) + ["grid_leds"] + grid_press(2, 0) + ["grid_leds"] + grid_press(5, 7) + ["advance 1500"] + ans_checkpoint()
    S["kria_mods_held"] = ans_base(grid=(16, 8)) + ["grid_key 10 7 1", "advance 30", "grid_leds"] + grid_press(2, 3) + grid_press(9, 3) + [
        "grid_leds", "grid_key 10 7 0", "advance 30", "grid_key 11 7 1", "advance 30", "grid_leds"] + grid_press(4, 0) + ["grid_leds",
        "grid_key 11 7 0", "advance 30", "grid_key 12 7 1", "advance 30", "grid_leds"] + grid_press(3, 3) + ["grid_leds", "grid_key 12 7 0",
        "advance 2000"] + ans_checkpoint()
    S["kria_preset_mode"] = ans_base(grid=(16, 8)) + press_button("front") + ["state", "grid_leds"] + grid_press(0, 0) + ["grid_leds", "state"] + press_button(
        "front") + ["state", "grid_leds", "advance 500"] + ans_checkpoint()
    S["mp_pages"] = ans_base(grid=(16, 8)) + press_button("key1") + ["state"] + grid_press(3, 0) + grid_press(7, 1) + grid_press(12, 2) + [
        "grid_leds", "button key1 1", "advance 60", "grid_leds"] + grid_press(5, 2) + ["grid_leds", "button key1 0", "advance 60",
        "button key2 1", "advance 60", "grid_leds"] + grid_press(2, 1) + ["grid_leds", "button key2 0", "advance 2000"] + ans_checkpoint()
    S["es_patterns"] = ans_base(grid=(16, 8)) + press_button("key1") + press_button("key1") + ["state", "grid_leds"] + grid_press(5, 5) + grid_press(
        8, 4) + ["grid_leds", "grid_key 0 0 1", "advance 50"] + grid_press(6, 3) + grid_press(9, 2) + ["grid_key 0 0 0", "advance 100", "grid_leds"] + \
        grid_press(0, 7) + ["grid_leds"] + press_button("key2") + ["state", "grid_leds"] + press_button("key1") + ["state", "grid_leds",
        "advance 2000"] + ans_checkpoint()
    S["levels_cycles_detail"] = ans_base(arc=4)
    for enc in range(4):
        S["levels_cycles_detail"] += ["arc_turn %d %d" % (enc, 17 * (enc + 1)), "advance 60", "arc_leds", "state"]
    S["levels_cycles_detail"] += press_button("key2") + ["arc_leds", "state"] + ["arc_turn 0 -40", "advance 300", "arc_leds"] + press_button(
        "key1") + ["state", "arc_leds", "arc_turn 1 50", "advance 2000"] + ans_checkpoint(False, True)
    S["stress_kria_long"] = ans_base(grid=(16, 8)) + grid_press(0, 0) + grid_press(4, 1) + grid_press(9, 2) + ["advance 15000"] + ans_checkpoint()
    return S


# ---- batch 3: more of our own --------------------------------------------------

def teletype_grid_scenarios():
    """teletype drives a grid of its own (G.* ops) and reads grid keys"""
    S = {}
    base = tt_base() + ["grid_connect 16 8", "advance 300", "state", "grid_leds"]
    S["ttgrid_leds_ops"] = base + sum((command(c) for c in ["G.LED 0 0 15", "G.LED 15 7 8", "G.REC 2 2 4 3 5 10", "G.RST",
                                                           "G.LED 3 3 12", "G.LEDC 3 3", "G.CLR"]), []) + ["advance 100", "grid_leds"] + sum(
        (command(c) for c in ["G.BTN 1 0 0 4 2 1 0 7", "G.BTN 2 6 0 2 2 0 0 9", "G.GBT 3 1 0 1 1 1 0 5 4 1", "G.FDR 1 8 0 6 1 0 0 1 12",
                              "G.FDR 2 8 2 1 4 1 0 1 10", "G.XYP 1 0 4 4 4 1 10 2", "G.GRP 1", "G.DIM 5"]), []) + ["advance 200", "grid_leds", "vars"]
    S["ttgrid_keys"] = base + sum((command(c) for c in ["G.BTN 1 0 0 4 2 1 0 7", "G.BTN 2 6 0 1 1 0 0 9", "G.FDR 1 8 2 1 4 1 0 1 10"]), []) + [
        "advance 100", "grid_leds"] + grid_press(1, 1) + ["grid_leds"] + sum((command(c) for c in ["A G.BTN.V 1", "B G.BTN.PR 1"]), []) + grid_press(6, 0) + [
        "grid_leds"] + grid_press(6, 0) + ["grid_leds"] + sum((command(c) for c in ["C G.BTN.V 2"]), []) + grid_press(8, 4) + ["grid_leds"] + sum(
        (command(c) for c in ["D G.FDR.V 1", "X G.BTNI", "Y G.FDRI", "Z G.BTNX 1"]), []) + checkpoint() + ["grid_leds"]
    S["ttgrid_script_triggers"] = tt_base(scene_hex({"1": ["TR.P 1", "A G.BTNI", "B G.BTN.V G.BTNI"], "2": ["CV 1 G.FDR.V 1"],
                                                      "I": ["G.BTN 1 0 0 8 4 1 0 7", "G.FDR 1 8 0 8 4 0 1 2 10", "G.BTN.SC 1 1", "G.FDR.SC 1 2"]})) + [
        "grid_connect 16 8", "advance 300", "grid_leds"] + grid_press(2, 1) + grid_press(5, 3) + grid_press(10, 2) + ["advance 100"] + checkpoint() + ["grid_leds"]
    S["ttgrid_visualizer_keys"] = base + command("G.LED 4 4 15") + key("alt-g") + ["advance 100", "screen_text"] + key("alt-right", "alt-right", "alt-down") + [
        "advance 70", "screen_text"] + key("alt-space") + ["advance 70", "screen_text", "grid_leds"] + key("alt-slash") + ["advance 70", "screen_text"] + key(
        "alt-backslash") + ["advance 70", "screen_text"] + key("alt-g") + ["advance 70", "screen_text"] + checkpoint()
    rng = random.Random(4242)
    for n in range(4):
        steps = base + sum((command(c) for c in ["G.BTN 1 0 0 8 4 1 0 7", "G.BTN 2 8 0 8 4 0 0 9", "G.FDR 1 0 4 16 4 0 0 1 12"]), []) + ["advance 100"]
        for _ in range(20):
            steps += grid_press(rng.randrange(16), rng.randrange(8)) + ["grid_leds"]
            if rng.random() < 0.3:
                steps += command("A G.BTN.V %d" % rng.randint(1, 2)) + ["vars"]
        S["ttgrid_random_%d" % n] = steps + checkpoint() + ["grid_leds"]
    return S


def ansible_batch3():
    S = {}
    rng = random.Random(31337)
    # arc apps fuzz
    for n in range(4):
        steps = ans_base(arc=4)
        if n % 2:
            steps += press_button("key1")
        for _ in range(30):
            r = rng.random()
            if r < 0.6:
                steps += ["arc_turn %d %d" % (rng.randrange(4), rng.randint(-40, 40)), "advance %d" % rng.choice([20, 60, 200])]
            elif r < 0.8:
                steps += ["advance %d" % rng.choice([100, 500])]
            elif r < 0.9:
                steps += press_button(rng.choice(["key1", "key2"]))
            else:
                steps += ["tr_in 1 1", "advance 10", "tr_in 1 0", "advance 50"]
            steps += ["arc_leds", "state"]
        S["arc_random_%d" % n] = steps + ["advance 1000"] + ans_checkpoint(False, True)
    # mp and es fuzz
    for app, presses in [("mp", 1), ("es", 2)]:
        for n in range(3):
            steps = ans_base(grid=(16, 8))
            for _ in range(presses):
                steps += press_button("key1")
            steps += ["state"]
            for _ in range(30):
                r = rng.random()
                if r < 0.65:
                    steps += grid_press(rng.randrange(16), rng.randrange(8), hold=rng.choice([30, 60, 150]))
                elif r < 0.8:
                    steps += ["advance %d" % rng.choice([50, 300, 800])]
                elif r < 0.9:
                    x, y = rng.randrange(16), rng.randrange(8)
                    steps += ["grid_key %d %d 1" % (x, y), "advance 40"] + grid_press(rng.randrange(16), rng.randrange(8)) + ["grid_key %d %d 0" % (x, y), "advance 25"]
                else:
                    steps += ["tr_in %d 1" % rng.randint(1, 2), "advance 10", "tr_in %d 0" % rng.randint(1, 2), "advance 30"]
                steps += ["grid_leds"]
            S["%s_random_%d" % (app, n)] = steps + ["advance 1000"] + ans_checkpoint()
    # external clock, long and jittery
    steps = ans_base(grid=(16, 8)) + grid_press(0, 0) + grid_press(2, 0) + ["patch 1 1", "advance 50"]
    for i in range(40):
        steps += ["tr_in 1 1", "advance %d" % rng.choice([5, 10, 20]), "tr_in 1 0", "advance %d" % rng.choice([80, 120, 160, 250])]
    S["kria_ext_clock_jitter"] = steps + ans_checkpoint()
    # ii follower in each app (known broken on the AVR32 side: A1), setters then getters
    for app, keypresses in [("kria", 0), ("mp", 1), ("es", 2)]:
        steps = ans_base(grid=(16, 8))
        for _ in range(keypresses):
            steps += press_button("key1")
        steps += ["state"]
        for cmd in ["00", "0100", "0200", "0301", "0401", "0500", "0600", "0a01", "1000", "1100", "8000", "8100", "8200", "8300", "8400"]:
            steps += ["ii_write 40 %s" % cmd, "advance 20", "ii_read 40 2", "state"]
        S["ii_%s_cmds" % app] = steps + ["advance 500"] + ans_checkpoint()
    # tt mode getters/setters for every documented ansible op (ANS.*, KR.*, MP.*, ES.*, LV.*, CY.*)
    steps = ["boot", "state", "advance 100"]
    for cmd, args in [(1, "0001"), (1, "0100"), (2, "00"), (3, "01"), (4, "0000c8"), (5, "0001"), (6, "000400"), (7, "01012c"), (8, "020100"), (9, "030800")]:
        steps += ["ii_write 32 %02x%s" % (cmd, args), "advance 30", "state"]
    for cmd in range(1, 10):
        steps += ["ii_write 32 %02x00" % (0x80 | cmd), "ii_read 32 2"]
    S["tt_ii_all_setters_getters"] = steps + ["advance 800"] + ans_checkpoint(False)
    # power-on with inputs patched / keys held
    S["boot_with_key_held"] = ["button key1 1", "boot", "advance 300", "state", "button key1 0", "advance 200", "state"]
    S["boot_front_held"] = ["button front 1", "boot", "advance 500", "state", "button front 0", "advance 300", "state"]
    S["boot_patched"] = ["patch 1 1", "boot", "advance 300", "state", "grid_connect 16 8", "advance 300"] + grid_press(0, 0) + [
        "advance 1000"] + ans_checkpoint()
    return S


# ---- batch 4: investigations, a snapshot after every command -------------------

def fine(steps, snap):
    out = []
    for st in steps:
        out.append(st)
        if st.startswith(("advance", "grid_key", "tr_in", "patch", "button", "arc_turn", "keys")):
            out += snap
    return out


def investigations_ansible():
    S = {}
    snap = ["state", "grid_leds", "log 0 100000"]
    steps = ans_base(grid=(16, 8)) + grid_press(0, 0) + ["patch 1 1", "advance 100"]
    for i in range(8):
        steps += ["tr_in 1 1", "advance 10", "tr_in 1 0", "advance 240"]
    S["inv_a3_ext_clock"] = fine(steps, snap)
    steps = ans_base(grid=(16, 8)) + ["grid_key 10 7 1", "advance 30"] + grid_press(2, 3) + grid_press(9, 3) + ["grid_key 10 7 0", "advance 30",
                                                                                                                 "advance 500"]
    S["inv_a6_loop_mod"] = fine(steps, ["state", "grid_leds"])
    steps = ans_base(grid=(16, 8)) + ["grid_key 10 7 1", "advance 30", "grid_key 2 3 1", "advance 30", "grid_key 9 3 1", "advance 30",
                                      "grid_key 9 3 0", "advance 30", "grid_key 2 3 0", "advance 30", "grid_key 10 7 0", "advance 30", "advance 500"]
    S["inv_a6_loop_mod_chord"] = fine(steps, ["state", "grid_leds"])
    steps = ans_base(grid=(16, 8)) + grid_press(0, 0) + ["patch 1 1"]
    for i in range(14):
        steps += ["advance 10", "state", "grid_leds"]
    S["inv_a3_patch"] = steps
    S["inv_a4_boot_t"] = ["boot", "state", "advance 100", "state", "grid_connect 16 8", "state", "advance 1", "state", "advance 1", "state",
                          "advance 10", "state", "advance 100", "state"]
    return S


def investigations_teletype():
    S = {}
    snap = ["state", "grid_leds", "screen_text", "vars"]
    steps = tt_base() + ["grid_connect 16 8", "advance 300"] + sum((command(c) for c in ["G.BTN 1 0 0 8 4 1 0 7", "G.BTN 2 8 0 8 4 0 0 9",
                                                                                           "G.FDR 1 0 4 16 4 0 0 1 12"]), []) + ["advance 100"]
    steps += ["grid_key 10 2 1", "advance 21", "grid_key 10 2 0", "advance 21", "advance 21", "advance 100", "grid_key 3 1 1", "advance 21",
              "grid_key 3 1 0", "advance 21", "advance 100"]
    S["inv_t2_button_block"] = fine(steps, snap)
    S["inv_t3_hid_phase"] = tt_base() + ["advance 100", "state"] + type_cmds("TR 1 1\n") + ["state", "log 0 100", "advance 10", "state", "log 0 100",
                                                                                           "advance 40", "state", "log 0 100", "advance 100", "log 0 100"]
    return S


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--native", required=True)
    ap.add_argument("--avr32", required=True, help="command line, quoted")
    ap.add_argument("--module", required=True, choices=["teletype", "ansible"])
    ap.add_argument("--out", required=True)
    ap.add_argument("--only")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("-v", action="store_true")
    ap.add_argument("--batch", type=int, default=1)
    ap.add_argument("--stderr-dir")
    ap.add_argument("--dump")
    ap.add_argument("--ops-dir", default="/Users/evanjohnson/repos/teletype-ev/docs/ops")
    args = ap.parse_args()
    global STDERR_DIR, DUMP
    STDERR_DIR = args.stderr_dir
    if args.dump:
        DUMP = open(args.dump, "w")
    if args.batch == 1:
        scenarios = teletype_scenarios() if args.module == "teletype" else ansible_scenarios()
    elif args.batch == 2 and args.module == "teletype":
        scenarios = {}
        scenarios.update(ops_scenarios(args.ops_dir))
        scenarios.update(keyboard_scenarios())
        scenarios.update(random_scene_scenarios())
        scenarios.update(stress_scenarios())
    elif args.batch == 2:
        scenarios = kria_targeted_scenarios()
    elif args.batch == 3 and args.module == "teletype":
        scenarios = teletype_grid_scenarios()
    elif args.batch == 3:
        scenarios = ansible_batch3()
    elif args.module == "teletype":
        scenarios = investigations_teletype()
    else:
        scenarios = investigations_ansible()
    if args.list:
        for k in scenarios:
            print(k, len(scenarios[k]))
        return
    rep = Report(args.out)
    native_argv = args.native.split()
    avr32_argv = args.avr32.split()
    total = 0
    for name, steps in scenarios.items():
        if args.only and args.only not in name:
            continue
        before = dict(rep.counts)
        dt = run_scenario(name, steps, native_argv, avr32_argv, rep, args.v)
        delta = {k: rep.counts.get(k, 0) - before.get(k, 0) for k in rep.counts}
        delta = {k: v for k, v in delta.items() if v}
        print("%-28s %3d steps %6.1fs  %s" % (name, len(steps), dt, delta or "clean"), flush=True)
        total += 1
    print("scenarios:", total, "discrepancies:", rep.counts)


if __name__ == "__main__":
    main()
