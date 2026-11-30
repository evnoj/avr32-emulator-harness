#!/usr/bin/env python3
"""Teletype bug hunt: drives the firmware in the AVR32 emulator with adversarial
input and records what the hardware would turn into a freeze, corruption or a
wrong answer.

  hunt.py --elf ~/repos/teletype-ev/module/teletype.elf --out report.jsonl [--jobs 10]
          [--only PATTERN] [--list] [--group ops,targeted,keys,random,scenes] [--seed N]

Each scenario boots a fresh emulator, enables the probes, runs its steps and
then checks:
  fault      exception / NULL access / division by zero recorded by the probes
  hang       the firmware's main loop stopped iterating
  stall      a main-loop iteration longer than STALL_MS
  stack      the stack went below the linker's 8 KB region
  queue      the firmware's event queue overflowed (events were dropped)
  dead_keys  a sentinel command typed afterwards was not executed
  value      a variable does not hold the documented result
  error      the emulator refused a command / died / timed out
"""
import argparse
import glob
import json
import os
import random
import re
import subprocess
import sys
import time
from concurrent.futures import ProcessPoolExecutor, as_completed

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "diff"))
import diffrun  # noqa: E402  (HID report encoding and scene_hex)

KEY_HOLD = 0          # hold each HID report until the firmware's 47 ms poll has seen it
SETTLE_MS = 25        # after each typed line
STALL_MS = 250
SENTINEL = ("Z 777", "z", 777)
TIMEOUT_S = 240

EMU = None            # argv prefix, set from --elf


# ---- scenario helpers --------------------------------------------------------

def keys(reports):
    return "keys %d %s" % (KEY_HOLD, " ".join(reports))


def type_line(text):
    """clear the line (the firmware keeps a failed line for editing), type text +
    enter, let the firmware act, then record the message line of the screen"""
    reps = chord_reports("ctrl-e") + chord_reports("ctrl-u") + diffrun.text_reports(text + "\n")
    return [keys(reps[i:i + 200]) for i in range(0, len(reps), 200)] + ["advance %d" % SETTLE_MS, "!check " + text]


def lines(*texts):
    out = []
    for t in texts:
        out += type_line(t)
    return out


def chord_reports(c):
    """like diffrun.chord_reports, plus a bare '-' key and modifier-only chords"""
    if c == "-":
        return diffrun.char_reports("-")
    parts = c.lower().split("-")
    if parts[-1] in diffrun.MOD:
        mods = 0
        for p in parts:
            mods |= diffrun.MOD[p]
        return [diffrun.report(mods), diffrun.RELEASE]
    return diffrun.chord_reports(c)


def chord(*chords):
    return [keys([r for c in chords for r in chord_reports(c)])]


def scene(scripts, description="BUG HUNT", patterns=None, raw=None):
    """scene_load argument: scripts is {"1": [...], "M": [...], "I": [...]}"""
    if raw is not None:
        return "scene_load 0 " + raw.encode("latin-1").hex()
    text = diffrun.scene_hex(scripts, description)
    if patterns:
        text = (bytes.fromhex(text).decode() + "\n\n#P\n" + patterns).encode().hex()
    return "scene_load 0 " + text


class Scenario:
    def __init__(self, name, group, steps, pre=(), expect=None, live=True, repro="", note=""):
        self.name, self.group, self.steps, self.pre = name, group, list(steps), list(pre)
        self.expect = expect or {}
        self.live = live
        self.repro = repro
        self.note = note


# ---- emulator driver ---------------------------------------------------------

class Emu:
    def __init__(self, argv):
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.t0 = time.time()

    def send(self, line):
        if time.time() - self.t0 > TIMEOUT_S:
            raise TimeoutError("scenario wall-clock budget exhausted at: " + line)
        try:
            self.p.stdin.write(line + "\n")
            self.p.stdin.flush()
        except BrokenPipeError:
            raise RuntimeError("emulator died before: " + line)
        import select
        remaining = TIMEOUT_S - (time.time() - self.t0)
        r, _, _ = select.select([self.p.stdout], [], [], max(1, remaining))
        if not r:
            raise TimeoutError("no reply within budget to: " + line)
        out = self.p.stdout.readline()
        if not out:
            raise RuntimeError("emulator died on: " + line)
        try:
            return json.loads(out)
        except ValueError:
            return {"ok": False, "error": "bad json: " + out[:200]}

    def close(self):
        try:
            self.p.stdin.write("quit\n")
            self.p.stdin.flush()
        except Exception:
            pass
        try:
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def run_scenario(sc, argv):
    res = {"name": sc.name, "group": sc.group, "findings": [], "repro": sc.repro, "note": sc.note,
           "steps": sc.pre + ["boot", "probe 1"] + sc.steps}
    emu = Emu(argv)
    try:
        for c in sc.pre:
            r = emu.send(c)
            if not r.get("ok"):
                res["findings"].append({"kind": "error", "detail": "pre-boot %r: %s" % (c, r.get("error"))})
        emu.send("boot")
        emu.send("probe 1")
        last_msg = ""
        for i, c in enumerate(sc.steps):
            if c.startswith("!check "):
                scr = emu.send("screen_text")
                msg = scr.get("lines", [""] * 8)[6] if scr.get("ok") else ""
                if msg and msg != last_msg:
                    res.setdefault("messages", []).append([c[7:], msg])
                    if re.match(r"(UNKNOWN WORD|COMMAND TOO LONG|NOT ENOUGH PARAMS|TOO MANY PARAMS|MOD NOT ALLOWED|EXTRA PRE SEP|NEED PRE SEP|BAD PRE SEP|NO SUB SEP|MOVE LEFT|NEED SPACE)", msg):
                        res["findings"].append({"kind": "parse", "detail": "%r -> %s" % (c[7:], msg)})
                last_msg = msg
                continue
            r = emu.send(c)
            if not r.get("ok"):
                res["findings"].append({"kind": "error", "detail": "step %d %r: %s" % (i, c[:80], r.get("error"))})
        emu.send("advance 200")
        p1 = emu.send("probes")
        emu.send("advance 300")
        p2 = emu.send("probes")
        if sc.live:
            for c in type_line(SENTINEL[0]):
                emu.send(c)
            emu.send("advance 60")
        v = emu.send("vars")
        res["probes"] = p2
        res["vars"] = v
        for ev in p2.get("events", []):
            res["findings"].append({"kind": "fault", "detail": "%s%s at %s (addr 0x%x, value %d, x%d, t=%.0fms)" % (
                ev["kind"], " " + ev["exception"] if "exception" in ev else (" " + ev["access"] if "access" in ev else ""),
                ev["where"], ev["addr"], ev["value"], ev["count"], ev["t_ms"]) if ev["kind"] != "event_drop" else
                "event queue full: event type %d dropped at %s (x%d)" % (ev["value"], ev["where"], ev["count"])})
        if p2.get("loop_iterations") == p1.get("loop_iterations"):
            res["findings"].append({"kind": "hang", "detail": "main loop made no progress in 300 ms (last at %s)" % p2.get("max_loop_caller")})
        elif p2.get("max_loop_ms", 0) > STALL_MS:
            res["findings"].append({"kind": "stall", "detail": "main-loop iteration of %.0f ms (caller %s)" % (p2["max_loop_ms"], p2["max_loop_caller"])})
        if p2.get("stack_free", 1) < 0:
            res["findings"].append({"kind": "stack", "detail": "stack overflowed the 8 KB region by %d bytes at %s" % (-p2["stack_free"], p2["stack_min_at"])})
        if sc.live and v.get("ok") and v.get(SENTINEL[1]) != SENTINEL[2]:
            res["findings"].append({"kind": "dead_keys", "detail": "sentinel %r not executed (%s=%r)" % (SENTINEL[0], SENTINEL[1], v.get(SENTINEL[1]))})
        for k, want in sc.expect.items():
            got = v.get(k)
            if got != want:
                res["findings"].append({"kind": "value", "detail": "%s = %r, expected %r" % (k, got, want)})
    except (RuntimeError, TimeoutError) as ex:
        res["findings"].append({"kind": "error", "detail": str(ex)})
    finally:
        emu.close()
    return res


# ---- scenario generators -----------------------------------------------------

EDGE = [-32768, 32767, 0, -1, 1, 63, 64, 999, 10000]


def ops_scenarios(ops_dir):
    """every documented op with edge-case arguments"""
    S = []
    seen = set()
    for f, name, proto, proto_set in diffrun.load_ops(ops_dir):
        if name in seen or not proto:
            continue
        seen.add(name)
        toks = proto.split()
        if toks[0] != name:
            continue
        args = [a for a in toks[1:] if a != "..."]
        sub = ":" in proto
        if sub:
            args = [a.rstrip(":") for a in args if a != ":" and not a.endswith("...")]
        ls = []
        nargs = len(args)
        if sub:
            for v in EDGE:
                ls.append("%s %s: A + A 1" % (name, " ".join(str(v) for _ in range(nargs))) if nargs else "%s: A + A 1" % name)
            ls.append("%s %s: SCRIPT 1" % (name, " ".join("2" for _ in range(nargs))))
        elif nargs == 0:
            ls.append("A %s" % name)
            if proto_set:
                for v in EDGE:
                    ls.append("%s %d" % (name, v))
        else:
            for v in EDGE:
                ls.append("%s %s" % (name, " ".join(str(v) for _ in range(nargs))))
            ls.append("%s %s" % (name, " ".join(str(EDGE[(i * 3) % len(EDGE)]) for i in range(nargs))))
            ls.append("A %s %s" % (name, " ".join("1" for _ in range(nargs))))
            if proto_set:
                st = proto_set.split()[1:]
                for v in (-32768, 32767, 999, -1):
                    ls.append("%s %s" % (name, " ".join(str(v) for _ in st)))
                ls.append("%s %s" % (name, " ".join(str(i + 1) for i in range(len(st)))))
        S.append(Scenario("op_" + name.replace("/", "_").replace("\\", "_"), "ops", lines(*ls),
                          repro="In live mode type each line:\n  " + "\n  ".join(ls)))
    return S


def targeted_scenarios():
    S = []

    def add(name, steps, **kw):
        S.append(Scenario(name, "targeted", steps, **kw))

    # ---- patterns: index arithmetic at the ends of the 64-entry arrays
    add("pat_ins_full", lines("P.N 0", "P.L 64", "P 63 1234", "PN.I 1 0", "P.INS 0 7", "A PN.I 1", "B P 0", "C P.L"),
        expect={"a": 0, "b": 7}, repro="P.N 0 / P.L 64 / P 63 1234 / PN.I 1 0 / P.INS 0 7 / PN.I 1 (expect 0)",
        note="P.INS on a full pattern shifts val[63] into the next pattern's index field")
    add("pat_rm_full", lines("P.N 0", "P.L 64", "PN.L 1 64", "PN.I 1 42", "P 63 5", "P.RM 0", "A P 63", "B PN.I 1"),
        expect={"a": 0}, repro="P.N 0 / P.L 64 / PN.L 1 64 / PN.I 1 42 / P 63 5 / P.RM 0 / P 63 (expect 0, firmware reads PN.I 1 = 42)")
    add("pat_prev_empty", lines("P.N 0", "P.L 0", "P.WRAP 1", "P.END 9", "P.PREV", "A P.I", "P.HERE 5", "B P.END"),
        expect={"a": 0, "b": 9}, repro="P.L 0 / P.WRAP 1 / P.END 9 / P.PREV / P.I (shows -1) / P.HERE 5 / P.END (now 5)",
        note="P.PREV on an empty wrapping pattern sets index -1; P.HERE then writes the END field")
    add("pat_prev_empty_pn", lines("PN.L 3 0", "PN.WRAP 3 1", "PN.PREV 3", "A PN.I 3", "PN.HERE 3 77", "B PN.END 3"), expect={"a": 0})
    add("pat_next_bounds", lines("P.L 1", "P.END 63", "P.WRAP 0", "P.NEXT", "P.NEXT", "P.NEXT", "A P.I"), expect={"a": 0})
    add("pat_index_edges", lines("P.I 100", "A P.I", "P.I -100", "B P.I", "P.L 5", "P -5 3", "C P -5", "P 100 9", "D P 63", "P -32768 1", "X P -32768"),
        expect={"c": 3, "d": 9})
    add("pat_pn_bounds", lines("PN 4 0 1", "PN 9 0 1", "PN -1 0 1", "PN.L 4 10", "PN.L 100 10", "PN.I 255 3", "A PN 4 0", "B PN -1 0"))
    add("pat_startend", lines("P.START 63", "P.END 0", "P.L 64", "P.NEXT", "P.NEXT", "P.PREV", "P.PREV", "A P.I", "P.MIN", "P.MAX", "P.SHUF", "P.REV", "P.ROT 100", "P.ROT -100"))
    add("pat_rot_rnd", lines("P.L 0", "P.ROT 5", "P.ROT -5", "P.RND", "P.SHUF", "P.REV", "P.MIN", "P.MAX", "P.L 64", "P.RND", "P.ROT 32767", "P.ROT -32768", "P.SHUF", "A P.L"))
    add("pat_pop_empty", lines("P.L 0", "A P.POP", "B P.POP", "P.PUSH 5", "C P.POP", "D P.POP", "X P.L"), expect={"x": 0})
    add("pat_push_full", lines("P.L 64", "P.PUSH 1", "P.PUSH 2", "A P.L", "P.INS 63 1", "P.INS 64 1", "P.INS -1 1", "B P.L"), expect={"a": 64})
    add("pat_rm_empty", lines("P.L 0", "P.RM 0", "P.RM -1", "P.RM 63", "P.RM 100", "A P.L"), expect={"a": 0})
    add("pat_plus_minus", lines("P.L 4", "P.+ 0 32767", "P.+ 0 1", "P.- 1 -32768", "P.- 1 1", "P.+W 0 100 200 300", "P.-W 0 100 200 300"))

    # ---- stack / queue / delay containers
    add("stack_overflow", lines(*(["S: A + A 1"] * 20 + ["A 0", "S.ALL", "B S.L", "S.CLR", "C S.L", "S.POP", "S.POP"])),
        expect={"c": 0})
    add("queue_empty", lines("Q.N 0", "A Q.AVG", "Q.N -1", "B Q.AVG", "Q.N 65", "C Q.N", "Q 5", "D Q", "X Q.AVG", "Q.N 64", "Y Q.AVG", "Q.CLR", "Q.GRW 1", "Q.SUM"),
        note="Q.AVG with an empty/zero-length queue divides by zero")
    add("queue_ops", lines("Q.N 1", "Q 7", "A Q.AVG", "Q.N 16", "Q.CLR", "B Q.AVG", "Q.I 100 5", "Q.I -1 5", "C Q.I 100", "Q.GRW 0", "Q.N 0", "Q.ADD 5", "Q.SUB 5", "Q.MUL 2", "Q.DIV 0", "Q.MOD 0", "Q.SUM", "Q.MIN", "Q.MAX", "Q.CP 0 5"))
    add("delay_overflow", lines(*(["DEL 100: A + A 1"] * 70 + ["DEL.CLR"])) + ["advance 300"], note="DELAY_SIZE is 64")
    add("delay_zero_neg", lines("DEL 0: A 1", "DEL -1: B 2", "DEL -32768: C 3", "DEL.X 0 10: D 4", "DEL.X -1 10: X 5", "DEL.X 100 0: Y 6", "DEL.R 0 10: Z 7", "DEL.R 100 -5: A 8",
                                "DEL.G 10 10 0 0: B 9", "DEL.G 10 10 -1 -1: B 9", "DEL.B 10 0: A 1", "DEL.B -1 65535: A 1", "DEL.B 0 32767: A 1") + ["advance 2000"],
        note="DEL.G with denominator 0; DEL.X/DEL.R with huge counts (DELAY_SIZE 64)")
    add("delay_recursive", chord("f1") + ["advance 3000"] + lines("DEL.CLR"),
        note="each DEL firing queues two more: exponential delay growth", pre=[scene({"1": ["DEL 1: SCRIPT 1", "DEL 1: SCRIPT 1", "A + A 1"]})])
    add("delay_from_del", chord("f1") + ["advance 200"], pre=[scene({"1": ["DEL 10: DEL 10: DEL 10: A + A 1"]})])

    # ---- control flow
    add("loop_huge", lines("L -32768 32767: A + A 1") + ["advance 2000"], note="65535 iterations of a loop in live mode")
    add("loop_reverse", lines("L 10 0: A + A 1", "L 0 0: B + B 1", "L 32767 -32768: C + C 1") + ["advance 2000"], expect={"b": 1})
    add("while_limit", lines("W 1: A + A 1", "W 1: W 1: B + B 1") + ["advance 5000"], note="WHILE_DEPTH 10000")
    add("nested_pre", lines("IF 1: IF 1: IF 1: IF 1: IF 1: A 1", "L 1 10: L 1 10: L 1 10: B + B 1", "L 1 3: IF 1: ELSE: C 1", "ELSE: A 2", "ELIF 1: A 3", "OTHER: A 4") + ["advance 1000"], expect={"a": 1, "b": 1000})
    add("script_recursion", chord("f1") + ["advance 500"] + lines("A 0", "SCRIPT 1") + ["advance 500"],
        note="a script calling itself", pre=[scene({"1": ["SCRIPT 1", "A + A 1"]})])
    add("script_mutual", chord("f1") + ["advance 300"] + chord("f3") + ["advance 300"], pre=[scene({"1": ["SCRIPT 2"], "2": ["SCRIPT 1"], "3": ["SCRIPT 3"]})])
    add("script_bounds", lines("SCRIPT 0", "SCRIPT 9", "SCRIPT 10", "SCRIPT 11", "SCRIPT -1", "SCRIPT 32767", "SCRIPT -32768", "$ 0", "$ 11", "SCRIPT.POL 0 0", "SCRIPT.POL 99 3", "MUTE 0", "MUTE 9", "MUTE -1 1", "A MUTE 100"))
    add("every_skip", lines("EVERY 0: A 1", "EVERY -1: A 2", "SKIP 0: A 3", "SKIP -1: A 4", "EVERY 32767: A 5", "SYNC -32768", "SYNC 32767", "SYNC 0", "OTHER: B 1", "PROB -1: C 1", "PROB 200: C 2", "PROB 100: C 3"), expect={"c": 3})
    add("init_kill", lines("INIT", "INIT.SCENE", "INIT.SCRIPT 0", "INIT.SCRIPT 10", "INIT.SCRIPT.ALL", "INIT.P 4", "INIT.P -1", "INIT.P.ALL", "INIT.CV 0", "INIT.CV 5", "INIT.CV.ALL", "INIT.TR 0", "INIT.TR 5", "INIT.TR.ALL", "INIT.DATA", "INIT.TIME", "KILL", "BREAK", "A 1"), expect={"a": 1})

    # ---- metro and the event queue
    add("metro_fast_heavy", lines("M 1", "M.ACT 1") + ["advance 3000"], note="metro at 1 ms with a heavy script: can the loop keep up?",
        pre=[scene({"M": ["L 1 64: P 0 RAND 100", "L 1 64: PN 1 0 RAND 100", "L 1 64: PN 2 0 RAND 100", "CV 1 RAND 16383", "TR.P 1", "A + A 1"]})])
    add("metro_min", lines("M 0", "M -1", "M -32768", "M 1", "M.ACT 1") + ["advance 1000"] + lines("M 1000"), expect={"m": 1000})
    add("metro_reset_flood", lines("M 1") + sum((["M.RESET"] and lines("M.RESET") for _ in range(10)), []) + ["advance 500"])
    add("tr_pulse_flood", lines("TR.TIME 1 1", "TR.TIME 2 0", "TR.TIME 3 -1", "TR.TIME 4 32767", "M 2", "M.ACT 1") + ["advance 2000"],
        note="TR.TIME 0 and negative", pre=[scene({"M": ["TR.P 1", "TR.P 2", "TR.P 3", "TR.P 4", "TR.P 1", "TR.P 2"]})])
    add("cv_slew_edges", lines("CV.SLEW 1 0", "CV 1 16383", "CV.SLEW 2 -1", "CV 2 16383", "CV.SLEW 3 32767", "CV 3 16383", "CV.SLEW 4 1", "CV 4 -32768", "CV.OFF 1 32767", "CV.OFF 2 -32768", "CV 1 32767", "CV.SET 2 -1") + ["advance 1500"])
    add("event_flood_keys", lines("M 1", "M.ACT 1") + [keys(diffrun.text_reports("A 1\n" * 40))] + ["advance 500"], note="typing while metro runs at 1 ms")

    # ---- strings, line length, parser
    add("line_32_chars", lines("A 1 B 2 C 3 D 4 X 5 Y 6 Z 7 T 8", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "A 1234567890123456789012345678901234567890", "A " + "+ " * 20 + "1", "A ".join([""] * 17) + "1"),
        note="line editor is 31 chars; 16 words max per command")
    add("parser_numbers", lines("A 32768", "B -32769", "C 99999999999", "D -99999999999", "X 0X7FFF", "Y 1E5", "Z --1", "A +1", "B 1-", "C -", "D - 1", "A 1.5"))
    add("parser_odd", lines("", " ", "   A 1", "A 1   ", ":", "A : B", ": A 1", "IF: A 1", "L: A 1", "IF 1:", "A 1 :: B 2", "A ; B", "# COMMENT", "A # 1", "A 1 ; B 2"))
    add("parser_many_subs", lines("IF 1: IF 1: IF 1: IF 1: IF 1: IF 1: IF 1: A 1", "L 1 2: L 1 2: L 1 2: L 1 2: L 1 2: A + A 1"))
    add("variables_math", lines("A / 1 0", "B % 1 0", "C / -32768 -1", "D % -32768 -1", "X * 32767 32767", "Y - -32768 1", "Z + 32767 1", "T LSH 1 32767", "A RSH 1 -1", "B LSH -1 100", "C EXP -32768", "D EXP 32767", "X SIN 32767", "Y COS -32768", "Z SCALE 0 0 0 0 5", "T SCL 0 0 5", "A WRAP 5 0 0", "B WRAP 5 10 0", "C QT 5 0", "D QT 5 -1", "X ER 0 0 0", "Y ER 32767 -1 5", "Z N 32767", "T N -32768", "A V 32767", "B VV -32768", "C JI 0 0", "D JI 32767 -1", "X RAND -32768", "Y RRAND 5 -5", "Z RRAND -32768 32767", "T TOSS", "A DRUNK.MIN 10", "A DRUNK.MAX -10", "A DRUNK", "A DRUNK", "A DRUNK.WRAP 1", "A DRUNK", "A DRUNK"),
        expect={}, note="division/modulo by zero and overflow")
    add("variables_bits", lines("A BSET 0 32767", "B BCLR 0 -1", "C BGET 1 100", "D BTOG 1 -32768", "X BREV 1", "Y BIT -1", "Z LSH 1 16", "T RSH -32768 15", "A EXP 65", "B SGN -32768", "C ABS -32768", "D ~ -32768"))
    add("time_ops", lines("TIME", "TIME 32767", "TIME -1", "TIME.ACT 0", "TIME.ACT 1", "A TIME", "LAST 0", "LAST 9", "LAST 11", "A LAST 1", "DEVICE.FLIP", "DEVICE.FLIP"))

    # ---- turtle
    add("turtle_bounds", lines("@F 100 100 -100 -100", "@F -32768 32767 32767 -32768", "@F 10 10 0 0", "@X 100", "@Y -100", "@MOVE 32767 32767", "@MOVE -32768 -32768", "@SPEED -1", "@SPEED 32767", "@SPEED 0", "@STEP", "@STEP", "@DIR 32767", "@DIR -32768", "@STEP", "@BUMP 1", "@STEP", "@WRAP 1", "@STEP", "@BOUNCE 1", "@STEP", "@F 5 5 5 5", "@STEP", "@STEP", "A @", "@ 5", "@SHOW 1", "@SHOW 0", "@FX1 99", "@FY1 -99", "@FX2 -1", "@FY2 70", "@STEP", "@STEP", "A @"))
    add("turtle_zero_frame", lines("@F 0 0 0 0", "@SPEED 1000", "@STEP", "@STEP", "@WRAP 1", "@STEP", "@BOUNCE 1", "@STEP", "@F 3 0 3 0", "@BOUNCE 1", "@STEP", "@STEP", "@STEP"))

    # ---- grid ops without a grid
    add("grid_no_grid", lines("G.RST", "G.CLR", "G.BTN 1 0 0 1 1 0 0 0", "G.BTN 300 0 0 1 1 0 0 0", "G.BTN -1 0 0 1 1 0 0 0", "G.BTN 1 -5 -5 100 100 0 0 0", "G.BTX 1 0 0 1 1 0 0 0 100 100", "G.BTX 1 0 0 1 1 0 0 0 -1 -1", "G.GBT 1 300", "G.GBX 1 0 0 300 300", "G.FDR 1 0 0 1 1 0 0 0 0", "G.FDR 80 0 0 1 1 0 0 0 0", "G.FDR 1 0 0 0 0 0 0 0 0", "G.FDR 1 0 0 1 1 -1 7 0 0", "G.FDR 1 0 0 1 1 100 7 0 0", "G.FDX 1 0 0 1 1 0 0 0 0 100 100", "G.FDR.N 1 32767", "G.FDR.V 1 -32768", "G.FDR.V 100 5", "G.GFD 1 300", "G.GFDX 1 0 0 300 300", "G.LED 100 100 15", "G.LED -1 -1 -1", "G.LED.C 100 100", "G.REC 0 0 300 300 15 0", "G.REC -100 -100 300 300 -1 -1", "G.RCT -5 -5 100 100 15 15", "G.GRP 1", "G.GRP 100", "G.GRP -1", "G.GRPI 100 1", "G.GRPI 1 100", "G.GRP.EN 100 1", "G.GRP.RST 100", "G.GRP.SW 100", "G.GRP.SC 100 100", "G.GBTN.V 100 1", "G.GBTN.L 100 1 1", "G.GBTN.C 100 1", "G.GBTN.I 100 1", "G.GBTN.W 100 1", "G.GBTN.H 100 1", "G.GBTN.X1 100", "G.GBTN.X2 100", "G.GBTN.Y1 100", "G.GBTN.Y2 100", "G.BTN.PR 300 1", "G.BTN.PR -1 1", "G.FDR.PR 100 5", "G.FDR.PR -1 5", "G.GBTN.PR 100 1", "G.GFDR.PR 100 1", "G.KEY 100 100 1", "G.KEY -1 -1 1", "G.DIM 100", "G.ROTATE 2", "G.ROTATE -1", "G.GRID 32767"))
    add("grid_group_scroll", lines("G.GRP 0", "G.BTN 0 0 0 16 16 0 0 0", "G.GRP.SC 0 32767", "G.GRP.SC 0 -32768", "G.FDR 0 0 0 16 1 0 1 0 0", "G.GRP.SW 0", "G.GRP.SC 0 1000", "G.BTN 0 0 0 1 1 0 0 0", "G.XYP 0 0 0", "G.XYP 300 300 1", "G.XYP -1 -1 1", "G.BTN.X 300", "G.BTN.Y -1", "G.FDR.X 300", "G.FDR.Y -1", "G.FDR.V 70"))

    # ---- II with nothing on the bus
    add("ii_no_responders", lines("II 0 0", "II -1 -1", "II 255 255", "IIA 0", "IIA 255", "IIS 0", "IIS1 0 0", "IIS2 0 0 0", "IIS3 0 0 0 0", "IIQ 0 0", "IIQ1 0 0 0", "IIQM 0 0", "IIM 0 0", "IIB 0 0", "IIB1 0 0 0", "IIB2 0 0 0 0", "IIB3 0 0 0 0 0", "IIBB 0 0", "IIBB1 0 0 0", "IIBB2 0 0 0 0", "IIBB3 0 0 0 0 0", "IIQ 1 2", "A IIQ 0 0", "JF.TR 1 1", "A JF.TR 1", "A TO.CV 1", "A ANS.APP", "A KR.PRE", "A ER301.CV 1", "A WS.PLAY", "A SC.CV 1", "A CROW.Q0", "A DISTING.Q", "A FADER 1", "A MATHS.CV 1", "A W/.PLAY", "A XY.CV 1"))
    add("ii_addr_loop", lines("II -32768 32767", "II 32767 -32768", "IIA -32768", "IIA 32767", "IIS1 -1 -1", "IIQ -1 -1", "IIQ1 -1 -1 -1") + ["advance 500"])

    # ---- scene / flash operations
    add("scene_ops", lines("SCENE 31", "SCENE 32", "SCENE -1", "SCENE 100", "SCENE -32768", "A SCENE", "SCENE.G 31", "SCENE.G 32", "SCENE.G -1", "SCENE.P 31", "SCENE.P -1", "SCENE.P 100", "A SCENE") + ["advance 500"],
        note="SCENE with an out-of-range slot reads flash beyond the 32 presets")
    add("scene_save_flood", lines(*(["SCENE 0"] * 5 + ["SCENE.P 1", "SCENE.P 2", "SCENE.P 3", "SCENE.P 31"])) + ["advance 500"])
    add("device_ops", lines("DEVICE.FLIP", "DEVICE.FLIP", "PARAM.SCALE 32767 -32768", "PARAM.SCALE 0 0", "A PARAM", "IN.SCALE -32768 32767", "IN.SCALE 5 5", "A IN", "PARAM.CALIB.MIN", "PARAM.CALIB.MAX", "IN.CALIB.MIN", "IN.CALIB.MAX", "A PARAM", "B IN", "CALIB.RESET", "PARAM.CALIB.RESET", "IN.CALIB.RESET", "CV.CAL 0 0 0", "CV.CAL 5 32767 32767", "CV.CAL.RESET", "CV.CAL.RESET"), expect={})
    add("rand_seed", lines("SEED 0", "SEED -32768", "SEED 32767", "RAND.SEED -1", "A RAND.SEED", "RAND.SEED 0", "TOSS.SEED 0", "P.SEED 0", "DRUNK.SEED 0", "A RAND 0", "B RAND -1", "C RRAND 0 0", "D RRAND 32767 32767", "X TOSS", "Y P.RND", "Z RAND -32768"))
    add("rand_zero_ranges", lines("A RRAND 7 7", "B RAND 0", "C RAND -32768", "D RRAND -32768 -32768", "X ER 0 1 5", "Y ER 5 0 5", "Z ER -1 -1 -1", "T SCALE 5 5 1 10 5", "A SCL 5 5 5", "B WRAP 10 5 5", "C WRAP 10 7 3", "D LIM 5 10 1", "X QT 7 0", "Y QT.S 7 0 0", "Z QT.CS 7 0 0", "T QT.B 7 0 0", "A QT.BX 7 0 0 0"),
        expect={"a": 7, "d": -32768}, note="RRAND with equal bounds, RAND 0, ER with zero fill/length, SCALE with equal input bounds")

    # ---- keyboard: live-mode editing extremes
    add("edit_history", chord("up") * 30 + chord("down") * 30 + lines("A 1") + chord("up") * 3 + chord("enter") + ["advance 50"] + chord("up", "up", "down", "down", "down", "down", "enter"))
    add("edit_cursor", [keys(diffrun.text_reports("A 1 B 2"))] + chord("left") * 40 + chord("right") * 40 + chord("home", "end", "home") + chord("delete") * 40 + chord("backspace") * 40
        + [keys(diffrun.text_reports("X 5"))] + chord("ctrl-left", "ctrl-left", "ctrl-left", "ctrl-right", "ctrl-right", "ctrl-right", "ctrl-w", "ctrl-u", "alt-d", "ctrl-backspace", "shift-delete", "shift-backspace") + lines("A 3"), expect={"a": 3})
    add("edit_clipboard", [keys(diffrun.text_reports("A 1 B 2 C 3 D 4 X 5 Y 6 Z 7"))] + chord("ctrl-c", "ctrl-v", "ctrl-v", "ctrl-v", "ctrl-x", "ctrl-v", "ctrl-v", "enter") + ["advance 50"] + chord("ctrl-v", "alt-v", "alt-c", "alt-x", "ctrl-v", "enter") + ["advance 50"] + lines("A 2"), expect={"a": 2})
    add("edit_overflow", [keys(diffrun.text_reports("A" * 200))] + chord("ctrl-c") + [keys(diffrun.text_reports("B" * 100))] + chord("ctrl-v", "ctrl-v", "ctrl-v", "home") + [keys(diffrun.text_reports("C" * 50))] + chord("enter") + ["advance 50"] + lines("A 4"), expect={"a": 4})
    add("live_toggles", chord("~", "~", "shift-d", "shift-d", "alt-g", "alt-g", "alt-/", "alt-/", "alt-\\", "alt-\\", "alt-left", "alt-right", "alt-up", "alt-down", "alt-shift-left", "alt-shift-up", "alt-space", "alt-g") + ["advance 300"] + lines("A 5"), expect={"a": 5})
    add("live_grid_vis", chord("alt-g") + ["advance 100"] + chord("alt-left") * 20 + chord("alt-up") * 20 + chord("alt-right") * 40 + chord("alt-down") * 40 + chord("alt-shift-right") * 20 + chord("alt-shift-down") * 20 + chord("alt-space", "alt-space", "alt-/", "alt-/", "alt-/") + ["advance 300"] + chord("alt-g") + lines("A 6"), expect={"a": 6})
    add("fkeys_all", chord(*["f%d" % i for i in range(1, 13)]) + chord(*["ctrl-f%d" % i for i in range(1, 11)]) + chord(*["ctrl-f%d" % i for i in range(1, 11)]) + ["advance 200"] + chord("f12") + lines("A 7"), expect={"a": 7})
    add("mode_cycle", chord("tab", "tab", "tab", "tab", "tab", "tab", "esc", "esc", "alt-esc", "esc", "alt-h", "alt-h", "f11", "f12", "win-esc") + ["advance 200"] + chord("f12") + lines("A 8"), expect={"a": 8})

    # ---- edit mode: scripts, selection, undo
    add("edit_mode_lines", chord("alt-f1") + ["advance 50"] + sum((lines("A + A %d" % i) for i in range(10)), []) + chord("shift-enter") * 8 + ["advance 50"] + chord("up") * 10 + chord("shift-down") * 10 + chord("alt-delete", "ctrl-z", "ctrl-z", "ctrl-z", "ctrl-z", "ctrl-z") + chord("alt-up") * 5 + chord("alt-down") * 10 + chord("alt-/", "alt-/", "ctrl-/") + ["advance 50"] + chord("]") * 12 + chord("[") * 12 + chord("f1") + ["advance 100"] + chord("f12") + lines("B 9"), expect={"b": 9},
        note="7th line in a 6-command script; selection beyond the script; undo past history")
    add("edit_mode_insert_full", chord("alt-f2") + ["advance 50"] + sum((lines("A %d" % i) for i in range(6)), []) + chord("up") * 6 + chord("shift-enter") * 3 + ["advance 50"] + [keys(diffrun.text_reports("B 1"))] + chord("shift-enter", "enter") + ["advance 50"] + chord("f12") + lines("C 1"), expect={"c": 1})
    add("edit_mode_comment_sel", chord("alt-f3") + ["advance 50"] + lines("A 1", "B 2", "C 3") + chord("up", "up", "shift-down", "shift-down", "alt-/", "alt-up", "alt-up", "alt-down", "alt-down", "alt-down", "alt-delete", "alt-delete", "ctrl-z", "f3") + ["advance 100"] + chord("f12") + lines("D 1"), expect={"d": 1})

    # ---- tracker mode
    add("tracker_nav", chord("f11") + ["advance 100"] + chord("down") * 70 + chord("up") * 70 + chord("right") * 6 + chord("left") * 6 + chord("alt-down") * 6 + chord("alt-up") * 6 + chord("alt-left", "alt-right", "ctrl-j", "ctrl-k", "ctrl-h", "ctrl-l") + ["advance 50"] + chord("f12") + lines("A 1"), expect={"a": 1})
    add("tracker_entry", chord("f11") + ["advance 100"] + [keys(diffrun.text_reports("99999"))] + chord("enter") + [keys(diffrun.text_reports("12345678901234567890"))] + chord("enter", "-", "-", "enter") + [keys(diffrun.text_reports("3"))] + chord("backspace") * 5 + chord("shift-backspace") * 5 + chord("enter", "shift-enter", "shift-enter", "space", "space", "enter") + ["advance 50"] + chord("f12") + lines("A 2"), expect={"a": 2})
    add("tracker_steps", chord("f11") + ["advance 100"] + chord("[") * 5 + chord("]") * 5 + chord("alt-[", "alt-]", "ctrl-[", "ctrl-]", "shift-[", "shift-]") + chord(*["alt-%d" % i for i in range(10)]) + chord(*["shift-alt-%d" % i for i in range(10)]) + chord("shift-l", "alt-l", "shift-s", "alt-s", "shift-e", "alt-e", "shift-2", "alt-x", "alt-c", "alt-v", "shift-alt-v", "ctrl-alt", "ctrl-shift") + ["advance 50"] + chord("f12") + lines("A 3"), expect={"a": 3})
    add("tracker_insert_full", lines("P.L 64", "PN.L 1 64") + chord("f11") + ["advance 100"] + chord("down") * 63 + chord("shift-alt-v") * 5 + chord("shift-enter") * 5 + chord("shift-backspace") * 70 + ["advance 50"] + chord("f12") + lines("A 4"), expect={"a": 4}, note="insert/duplicate at row 63 of a full pattern")
    add("tracker_length_edges", chord("f11") + ["advance 100"] + chord("down") * 63 + chord("shift-l", "shift-s", "shift-e") + chord("up") * 63 + chord("shift-e", "shift-s", "shift-l") + chord("alt-l", "alt-s", "alt-e") + ["advance 50"] + chord("f12") + lines("A P.L", "B P.START", "C P.END"))

    # ---- preset read/write modes
    add("preset_read", chord("esc") + ["advance 100"] + chord("]") * 40 + chord("[") * 40 + chord("down") * 40 + chord("up") * 40 + chord("right") * 5 + chord("left") * 5 + chord("enter") + ["advance 500"] + chord("f12") + lines("A 1"), expect={"a": 1})
    add("preset_write", chord("alt-esc") + ["advance 100"] + chord("]") * 35 + chord("down") * 40 + sum((lines("DESC LINE %d" % i) for i in range(35)), []) + chord("shift-enter") * 5 + [keys(diffrun.text_reports("X" * 40))] + chord("enter", "alt-enter") + ["advance 1500"] + chord("f12") + lines("A 2"), expect={"a": 2},
        note="33+ description lines (SCENE_TEXT_LINES 32) and a save")
    add("preset_write_save_many", chord("alt-esc") + ["advance 100"] + sum((chord("alt-enter") + ["advance 800"] for _ in range(4)), []) + chord("f12") + lines("A 3"), expect={"a": 3})
    add("help_mode", chord("alt-h") + ["advance 100"] + chord("]") * 20 + chord("[") * 25 + chord("down") * 100 + chord("up") * 120 + chord("ctrl-f", "ctrl-s", "ctrl-r", "ctrl-f", "ctrl-f") + [keys(diffrun.text_reports("ZZZZZZ"))] + chord("ctrl-f", "ctrl-r") + ["advance 50"] + chord("alt-h") + ["advance 50"] + chord("f12") + lines("A 4"), expect={"a": 4})

    # ---- init script / metro at boot from a loaded scene
    add("init_script_recursion", ["advance 1000"], pre=[scene({"I": ["SCRIPT 9", "A + A 1"], "M": ["SCRIPT 8", "SCRIPT 10"], "8": ["SCRIPT 9"]})], note="init script runs itself via SCRIPT 9")
    add("init_heavy", ["advance 2000"], pre=[scene({"I": ["L 1 32767: A + A 1", "L 1 32767: B + B 1", "L 1 32767: C + C 1", "L 1 32767: D + D 1", "L 1 32767: X + X 1", "L 1 32767: Y + Y 1"]})])
    add("init_scene_switch", lines("SCENE 0") + ["advance 2000"], pre=[scene({"I": ["SCENE 1"]})], note="INIT loading another scene; the loaded scene's init may chain")
    add("metro_scene_switch", lines("M 20", "M.ACT 1") + ["advance 2000"], pre=[scene({"M": ["SCENE 0"]})], note="metro script loading the scene from flash every 20 ms")
    add("script_kill_self", chord("f1", "f2", "f3", "f4") + ["advance 500"], pre=[scene({"1": ["KILL", "A 1"], "2": ["INIT.SCRIPT 2", "B 1"], "3": ["INIT.SCENE", "C 1"], "4": ["INIT", "D 1"]})])
    add("every_in_del", chord("f1") + ["advance 1000"], pre=[scene({"1": ["DEL 1: EVERY 2: A + A 1", "DEL 1: SKIP 2: B + B 1", "L 1 100: DEL 1: A + A 1"]})])
    add("stack_in_metro", lines("M 2", "M.ACT 1") + ["advance 1000"] + lines("S.ALL", "S.CLR"), pre=[scene({"M": ["S: TR.P 1", "S: TR.P 2", "S: A + A 1"]})])
    return S


def scene_file_scenarios():
    """malformed scene files, as they would arrive from a USB stick"""
    S = []

    def add(name, raw=None, scripts=None, patterns=None, steps=(), **kw):
        pre = [scene(scripts or {}, patterns=patterns, raw=raw)]
        S.append(Scenario("scene_" + name, "scenes", list(steps) or lines("A P.L", "B PN.L 1", "C P.START", "D P.END") + chord("f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10") + ["advance 500"], pre=pre, **kw))

    add("pattern_len_999", patterns="999\t999\t999\t999\n1\t1\t1\t1\n0\t0\t0\t0\n63\t63\t63\t63\n" + "1\t2\t3\t4\n" * 64,
        steps=lines("A P.L", "P.RM 0", "P.POP", "P.NEXT", "P.PREV", "P.INS 0 1", "B P.L", "P.N 1", "P.RM 5", "P.N 2", "P.RM 60", "P.N 3", "P.RM 0") + ["advance 300"],
        note="pattern length 999 from a scene file is never clamped; P.RM then shifts 2 KB beyond the pattern")
    add("pattern_len_neg", patterns="-5\t-32768\t32767\t65535\n-1\t2\t-2\t3\n-100\t100\t-32768\t32767\n-100\t100\t-32768\t32767\n" + "-32768\t32767\t0\t0\n" * 64,
        steps=lines("P.NEXT", "P.PREV", "P.HERE 1", "A P.L", "P.MIN", "P.MAX", "P.SHUF", "P.REV", "P.ROT 1", "P.RND", "PN.NEXT 1", "PN.PREV 1", "PN.HERE 1 1", "PN.NEXT 2", "PN.PREV 2", "PN.NEXT 3", "PN.PREV 3", "PN.POP 1", "PN.RM 1 0", "PN.RM 2 0", "PN.RM 3 0") + ["advance 300"])
    add("pattern_65_rows", patterns="64\t64\t64\t64\n0\t0\t0\t0\n0\t0\t0\t0\n63\t63\t63\t63\n" + "7\t7\t7\t7\n" * 66, steps=lines("A PN.I 1", "B PN.I 2", "C PN.I 3"), expect={"a": 0, "b": 0, "c": 0},
        note="65th value row writes val[64] = the next pattern's index")
    add("pattern_many_cols", patterns="4\t4\t4\t4\t4\t4\t4\t4\t4\t4\n" * 70)
    add("pattern_huge_numbers", patterns="99999999999\t-99999999999\t123456789012345\t0\n" * 70)
    add("pattern_garbage", patterns="abc\tdef\n\t\t\t\t\t\t\n-\t-\t-\t-\n--5\t5-\t5--5\t-\n" + "x" * 500 + "\n")
    add("script_32_chars", scripts={"1": ["A 1234567890123456789012345678901", "B 12345678901234567890123456789012345678", "C 1 D 2 X 3 Y 4 Z 5 T 6 A 7 B 8 C 9 D 10 X 11"]},
        steps=chord("f1") + ["advance 100"] + lines("A 2"), note="deserializer's 32-char input buffer is not NUL terminated for a 32-char line")
    add("script_7_lines", scripts={"1": ["A %d" % i for i in range(10)], "M": ["B %d" % i for i in range(8)], "I": ["C %d" % i for i in range(8)]}, steps=chord("f1", "f9", "f10") + ["advance 200"] + lines("D 1"), expect={"d": 1})
    add("script_bad_ids", raw="DESC\n\n#0\nA 1\n\n#9\nA 2\n\n#A\nA 3\n\n#Z\nA 4\n\n#\nA 5\n\n#1\nA 6\n\n#\x7f\nA 7\n\n#\xff\nA 8\n\n#1234\nA 9\n")
    add("script_ids_symbols", raw="DESC\n\n#!\nA 1\n#$\nA 2\n#%\nA 3\n#'\nA 4\n#(\nA 5\n#)\nA 6\n#*\nA 7\n#+\nA 8\n#,\nA 9\n#-\nA 10\n#.\nA 11\n#/\nA 12\n", note="'#' followed by a char below '1' gives a negative script index")
    add("text_overflow", raw="\n".join(["X" * 100] * 40) + "\n\n#1\nA 1\n")
    add("text_no_newline_end", raw="DESC\n\n#1\nA 1")
    add("text_only_pounds", raw="#\n#\n#\n#\n#\n#\n#\n#P\n#G\n#M\n#I\n#\n")
    add("crlf_mixed", raw="DESC\r\n\r\n#1\r\nA 1\rB 2\r\n\r#P\r\n1\t1\t1\t1\r\n")
    add("grid_short", raw="DESC\n\n#G\n0101\n")
    add("grid_long", raw="DESC\n\n#G\n" + "1" * 1000 + "\n" + "\t".join(["99999"] * 200) + "\n" + "\t".join(["-5"] * 100) + "\n")
    add("grid_garbage", raw="DESC\n\n#G\n" + "x9-\t" * 300 + "\n")
    add("binary_junk", raw="".join(chr((i * 37) % 256) for i in range(4000)))
    add("huge_file", raw="DESC\n" + ("#1\nA 1\n" * 3000))
    add("empty", raw="")
    add("patterns_then_scripts", raw="DESC\n\n#P\n1\t1\t1\t1\n#1\nA 1\n#P\n64\t64\t64\t64\n#2\nB 1\n")
    add("nested_pound", raw="DESC\n#1\n#2\nA 1\n##3\nB 1\n # 4\nC 1\n")
    return S


# ---- random generators -------------------------------------------------------

def op_names(ops_dir):
    names = []
    for f, name, proto, _ in diffrun.load_ops(ops_dir):
        if proto and proto.split()[0] == name:
            names.append((name, proto))
    return names


def random_line_scenarios(ops_dir, seed, count):
    S = []
    names = op_names(ops_dir)
    nums = ["0", "1", "-1", "2", "7", "63", "64", "100", "-100", "999", "16383", "32767", "-32768", "10000"]
    varnames = ["A", "B", "C", "D", "X", "Y", "Z", "T", "I", "O", "DRUNK", "FLIP", "IN", "PARAM"]

    def expr(rng, depth):
        if depth <= 0 or rng.random() < 0.5:
            return rng.choice(nums) if rng.random() < 0.7 else rng.choice(varnames)
        name, proto = rng.choice(names)
        if ":" in proto:
            return rng.choice(nums)
        n = len(proto.split()) - 1
        return " ".join([name] + [expr(rng, depth - 1) for _ in range(n)])

    def line(rng):
        r = rng.random()
        if r < 0.3:
            return "%s %s" % (rng.choice(varnames[:8]), expr(rng, 2))
        name, proto = rng.choice(names)
        n = len(proto.split()) - 1
        if ":" in proto:
            n = len([a for a in proto.split()[1:] if a not in (":", "...") and not a.endswith(":")])
            return "%s %s: %s" % (name, " ".join(expr(rng, 1) for _ in range(n)), line(rng)) if n else "%s: %s" % (name, line(rng))
        return " ".join([name] + [expr(rng, 1) for _ in range(n)])

    for k in range(count):
        rng = random.Random(seed * 1000 + k)
        ls = [line(rng)[:31] for _ in range(18)]
        S.append(Scenario("rand_lines_%d_%d" % (seed, k), "random", lines(*ls), repro="Type in live mode:\n  " + "\n  ".join(ls)))
    return S


def random_key_scenarios(seed, count):
    S = []
    pool = (["enter", "esc", "tab", "backspace", "delete", "space", "up", "down", "left", "right", "home", "end", "[", "]", "~", "-", "/", "\\", ":"]
            + [chr(97 + i) for i in range(26)] + [str(i) for i in range(10)]
            + ["f%d" % i for i in range(1, 13)] + ["alt-esc", "win-esc", "alt-h", "alt-g", "shift-d", "alt-/", "alt-\\", "alt-space", "alt-enter", "shift-enter", "alt-delete", "alt-up", "alt-down", "alt-left", "alt-right",
               "shift-up", "shift-down", "shift-alt-left", "shift-alt-right", "ctrl-z", "ctrl-x", "ctrl-c", "ctrl-v", "alt-x", "alt-c", "alt-v", "shift-alt-v", "shift-l", "shift-s", "shift-e", "alt-l", "alt-s", "alt-e",
               "shift-backspace", "shift-delete", "alt-backspace", "ctrl-backspace", "alt-d", "ctrl-u", "ctrl-w", "ctrl-a", "ctrl-e", "ctrl-f", "ctrl-s", "ctrl-r", "ctrl-n", "ctrl-p", "ctrl-j", "ctrl-k", "ctrl-h", "ctrl-l",
               "alt-[", "alt-]", "ctrl-[", "ctrl-]", "shift-[", "shift-]", "alt-f1", "alt-f2", "alt-f9", "alt-f10", "ctrl-f1", "ctrl-f9", "ctrl-alt", "ctrl-shift", "shift-2", "f11", "f12"]
            + ["alt-%d" % i for i in range(10)] + ["shift-alt-%d" % i for i in range(10)])
    for k in range(count):
        rng = random.Random(seed * 1000 + k)
        seq = [rng.choice(pool) for _ in range(250)]
        reps = []
        for c in seq:
            try:
                reps += chord_reports(c)
            except KeyError:
                pass
        steps = [keys(reps[i:i + 200]) for i in range(0, len(reps), 200)] + ["advance 200"] + chord("f12") + ["advance 100"]
        S.append(Scenario("rand_keys_%d_%d" % (seed, k), "keys", steps, repro="Key sequence (chords, in order): " + " ".join(seq)))
    return S


def random_scene_scenarios(ops_dir, seed, count):
    """random scripts in all slots, then run everything"""
    S = []
    names = op_names(ops_dir)
    nums = ["0", "1", "-1", "63", "64", "100", "32767", "-32768", "3", "RAND 100", "A", "B", "P.HERE", "P.NEXT"]
    for k in range(count):
        rng = random.Random(seed * 1000 + k)

        def line():
            name, proto = rng.choice(names)
            if ":" in proto:
                return "L 1 %s: %s %s" % (rng.choice(["4", "64", "999"]), rng.choice(["A", "B", "P.NEXT", "TR.P 1", "CV 1 RAND 16383", "SCRIPT %s" % rng.choice(["1", "2", "9", "10"])]), rng.choice(nums) if rng.random() < 0.5 else "")
            n = len(proto.split()) - 1
            return " ".join([name] + [rng.choice(nums) for _ in range(n)])
        scripts = {s: [line()[:31] for _ in range(rng.randint(1, 6))] for s in ["1", "2", "3", "4", "5", "6", "7", "8", "M", "I"]}
        steps = lines("M 50", "M.ACT 1") + chord(*["f%d" % i for i in range(1, 11)]) + ["advance 1500"] + lines("M.ACT 0", "DEL.CLR") + ["advance 200"]
        S.append(Scenario("rand_scene_%d_%d" % (seed, k), "random", steps, pre=[scene(scripts)],
                          repro="Scene file:\n" + bytes.fromhex(diffrun.scene_hex(scripts, "RANDOM")).decode()))
    return S


# ---- main --------------------------------------------------------------------

def main():
    global EMU
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True)
    ap.add_argument("--emu", default=os.path.join(HERE, "..", "..", "build", "avr32emu"))
    ap.add_argument("--ops-dir", default=os.path.expanduser("~/repos/teletype-ev/docs/ops"))
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--only", default=None)
    ap.add_argument("--group", default="ops,targeted,scenes,random,keys")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--random-count", type=int, default=40)
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    EMU = [a.emu, "-s", "teletype", a.elf]
    groups = a.group.split(",")
    S = []
    if "ops" in groups:
        S += ops_scenarios(a.ops_dir)
    if "targeted" in groups:
        S += targeted_scenarios()
    if "scenes" in groups:
        S += scene_file_scenarios()
    if "random" in groups:
        S += random_line_scenarios(a.ops_dir, a.seed, a.random_count)
        S += random_scene_scenarios(a.ops_dir, a.seed, a.random_count // 2)
    if "keys" in groups:
        S += random_key_scenarios(a.seed, a.random_count // 2)
    if a.only:
        S = [s for s in S if re.search(a.only, s.name)]
    if a.list:
        for s in S:
            print(s.group, s.name, len(s.steps))
        return
    print("%d scenarios, %d jobs" % (len(S), a.jobs), file=sys.stderr)
    t0 = time.time()
    n_bad = 0
    with open(a.out, "w") as out, ProcessPoolExecutor(a.jobs) as pool:
        futs = {pool.submit(run_scenario, s, EMU): s for s in S}
        for i, f in enumerate(as_completed(futs)):
            r = f.result()
            out.write(json.dumps(r) + "\n")
            out.flush()
            if r["findings"]:
                n_bad += 1
                print("[%d/%d] %s: %s" % (i + 1, len(S), r["name"], "; ".join("%s: %s" % (x["kind"], x["detail"]) for x in r["findings"])), file=sys.stderr)
            elif (i + 1) % 25 == 0:
                print("[%d/%d] ... %.0fs" % (i + 1, len(S), time.time() - t0), file=sys.stderr)
    print("done: %d scenarios, %d with findings, %.0fs" % (len(S), n_bad, time.time() - t0), file=sys.stderr)


if __name__ == "__main__":
    main()
