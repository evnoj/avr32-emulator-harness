// avr32-harness: command line interface to the monome module emulator harness.

import { spawn } from "node:child_process";
import { existsSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { basename, join, resolve } from "node:path";
import { parseArgs } from "node:util";
import { pathToFileURL } from "node:url";
import { AnsibleSession } from "./ansible.ts";
import { defaultBackend, detectModule, Harness } from "./harness.ts";
import { formatPerf, runPerf, type PerfScenario } from "./perf.ts";
import { BACKENDS, FIRMWARE_BUILD, FIRMWARE_ELF, GUEST_LOG, type Backend, type ModuleName } from "./protocol.ts";
import type { Session } from "./session.ts";
import { TeletypeSession } from "./teletype.ts";
import { connectDaemon, gitRoot, hostSocket, repoRoot, stopDaemon, vmDestroy, vmDown, vmShell, vmStatus, vmUp } from "./vm.ts";

const USAGE = `usage: avr32-harness <command> [options]

Emulated monome modules (teletype, ansible) for testing firmware without hardware.
The module is detected from the worktree.

VM and daemon:
  vm up | down | status | destroy     manage the lima VM
  vm restart-daemon                   restart ttd (after changing the harness's src/)
  vm logs                             show the ttd log
  build [--clean]                     build the emulator for the worktree
  firmware                            build the worktree's AVR32 firmware (the ELF the
                                      avr32 backend runs) in the monome-build-fw VM

Sessions (an emulated module; persists between commands):
  start [--link ID] [--nvram PATH] [--no-build] [--no-boot] [--profile]
        teletype: [--scene FILE] [--slot N=FILE]... [--select N]
        ansible:  [--preset FILE]
                                      start a session; prints its id. --link joins
                                      another session's rack (shared i2c and clock)
  sessions                            list sessions
  stop [ID] | stop --all              close sessions

Any module (act on the latest session for the worktree, or -s ID):
  advance MS                          advance virtual time
  state                               time, CV volts, TR, module state
  log [--since SEQ] [--type cv,tr,ii_tx,ii_rx]  output change log
  trigger N [--ms MS] | tr-in N 0|1   trigger inputs
  button NAME press|release|tap [--ms MS]   teletype: front; ansible: key1 key2 front
  grid connect [16x8|16x16|8x8] [--mono] | grid disconnect
  grid press X Y [--ms MS] | grid down X Y | grid up X Y
  grid show [--png FILE]              LED levels
  arc connect [4|2] | arc turn N DELTA | arc show
  ii-response ADDR CMD HEX            canned reply from an i2c follower not in the rack
  ii-write ADDR HEX | ii-read ADDR LEN   act as an i2c leader talking to the module
  raw CMD...                          raw emulator protocol commands

teletype:
  type TEXT... | run LINE... | key CHORD...   keyboard (see README: Keys)
  screen [--png FILE] [--ascii] [--scale N]   | wait-text PATTERN [--timeout MS]
  in VOLTS | param POS                IN jack (0-10), PARAM knob (0-1)
  vars | scene-dump [live|SLOT]

ansible:
  preset-dump [--out FILE]            all app state as preset JSON
  patch in1 on|off                    cable in IN1 (external clock)

Testing:
  test [FILES...]                     run node:test e2e tests (default: tests/e2e/ in
                                      the worktree)
  perf SCENARIO [--baseline REF|PATH] [--top N]
                                      profile a scenario module under callgrind;
                                      compare with a git ref or worktree

Options:
  -s, --session ID     session to act on
  -w, --worktree PATH  firmware worktree (default: git root of cwd)
  --backend native|avr32  emulator backend for build/start/test (default:
                       $AVR32_HARNESS_BACKEND, else native). native compiles the
                       firmware for Linux against mock hardware; avr32 runs the
                       firmware's real AVR32 build instruction by instruction
                       (slower, faithful timing; see avr32emu/README.md)
  --json               machine readable output
`;

const { values: opts, positionals } = parseArgs({
  allowPositionals: true,
  strict: false,
  options: {
    session: { type: "string", short: "s" },
    worktree: { type: "string", short: "w" },
    backend: { type: "string" },
    json: { type: "boolean" },
    help: { type: "boolean", short: "h" },
    scene: { type: "string" },
    slot: { type: "string", multiple: true },
    select: { type: "string" },
    preset: { type: "string" },
    nvram: { type: "string" },
    link: { type: "string" },
    "no-build": { type: "boolean" },
    "no-boot": { type: "boolean" },
    profile: { type: "boolean" },
    clean: { type: "boolean" },
    all: { type: "boolean" },
    ms: { type: "string" },
    png: { type: "string" },
    out: { type: "string" },
    ascii: { type: "boolean" },
    mono: { type: "boolean" },
    scale: { type: "string" },
    since: { type: "string" },
    type: { type: "string" },
    timeout: { type: "string" },
    baseline: { type: "string" },
    top: { type: "string" },
  },
});

const json = Boolean(opts.json);
const log = (msg: string) => process.stderr.write(`avr32-harness: ${msg}\n`);

function print(human: string, data: unknown) {
  console.log(json ? JSON.stringify(data, (_k, v) => (v instanceof Uint8Array ? Buffer.from(v).toString("hex") : v)) : human);
}

function fail(msg: string): never {
  throw new Error(msg);
}

function int(arg: unknown, what: string, min = 0, max = Number.MAX_SAFE_INTEGER): number {
  const n = Number(arg);
  if (typeof arg !== "string" || arg === "" || !Number.isInteger(n) || n < min || n > max)
    fail(`expected ${what} (integer ${min}-${max}), got ${JSON.stringify(arg)}`);
  return n;
}

function float(arg: unknown, what: string): number {
  const n = Number(arg);
  if (typeof arg !== "string" || arg === "" || !Number.isFinite(n))
    fail(`expected ${what} (number), got ${JSON.stringify(arg)}`);
  return n;
}

function backend(): Backend {
  const b = opts.backend as string | undefined;
  if (b === undefined) return defaultBackend();
  if (!(BACKENDS as string[]).includes(b)) fail(`--backend ${b}; expected ${BACKENDS.join(" or ")}`);
  return b as Backend;
}

async function harness(): Promise<Harness> {
  return Harness.connect({ worktree: opts.worktree as string | undefined, backend: backend(), log });
}

async function buildVmStatus(vm: string): Promise<string> {
  const out = await new Promise<string>((res) => {
    const c = spawn("limactl", ["list", "--json"], { stdio: ["ignore", "pipe", "ignore"] });
    let o = "";
    c.stdout.on("data", (d: Buffer) => (o += d.toString()));
    c.on("close", () => res(o));
  });
  for (const line of out.split("\n")) {
    if (!line.trim()) continue;
    const inst = JSON.parse(line);
    if (inst.name === vm) return inst.status;
  }
  return "Missing";
}

// Builds the firmware's own AVR32 ELF with the dewb/monome-build toolchain
// container, run by nerdctl in the monome-build-fw lima VM (AVR32_BUILD_VM).
async function buildFirmware(): Promise<string> {
  const root = await gitRoot(resolve((opts.worktree as string | undefined) ?? process.cwd()));
  const module = detectModule(root);
  const build = FIRMWARE_BUILD[module];
  const vm = process.env.AVR32_BUILD_VM ?? "monome-build-fw";
  // In a linked worktree ".git" is a file, so the makefiles' ../.git/HEAD and
  // ../.git/index prerequisites don't exist: --old-file lets make accept that.
  // Mounting the main checkout at its own path (rather than /target) makes the
  // absolute gitdir that file names resolve inside the container, so the
  // version string still comes out right; the stale one is removed first
  // because --old-file would otherwise keep it.
  const main = await repoRoot(root);
  const linked = main !== root;
  const old = linked ? " -o ../.git/HEAD -o ../.git/index" : "";
  const inner = build.make + old;
  if (linked) rmSync(join(root, build.gitVersion), { force: true });
  const mount = linked ? [`${main}:${main}`, "-w", root] : [`${root}:/target`];
  const status = await buildVmStatus(vm);
  if (status === "Missing")
    fail(`lima VM ${vm} not found; it provides the dewb/monome-build toolchain container (set AVR32_BUILD_VM to use another)`);
  if (status !== "Running") {
    log(`starting VM ${vm}`);
    await new Promise<void>((res, rej) => {
      const c = spawn("limactl", ["start", "--tty=false", vm], { stdio: ["ignore", "ignore", "inherit"] });
      c.on("close", (code) => (code === 0 ? res() : rej(new Error(`limactl start ${vm} failed (exit ${code})`))));
    });
  }
  log(`building ${module} firmware in ${root} (${vm})`);
  const child = spawn(
    "limactl",
    ["shell", vm, "nerdctl", "run", "--rm", "-v", ...mount, "dewb/monome-build", inner],
    { stdio: "inherit" },
  );
  const code = await new Promise<number>((r) => child.on("close", (c) => r(c ?? 1)));
  if (code !== 0) fail(`firmware build failed (exit ${code})`);
  const elf = join(root, FIRMWARE_ELF[module]);
  if (!existsSync(elf)) fail(`build finished but ${elf} is missing`);
  return elf;
}

async function session(h: Harness): Promise<Session> {
  const id = (opts.session as string | undefined) ?? process.env.AVR32_SESSION;
  if (id) return h.attach(id);
  const all = await h.sessions();
  const mine = all.filter((s) => s.worktree === h.worktree);
  const latest = (mine.length ? mine : all).sort((a, b) => a.createdAt.localeCompare(b.createdAt)).at(-1);
  if (!latest) fail("no sessions; start one with `avr32-harness start`");
  return h.attach(latest.id);
}

// "\n", "\t" and "\\" escapes in typed text
const unescape = (s: string) => s.replace(/\\([nt\\])/g, (_m, c) => (c === "n" ? "\n" : c === "t" ? "\t" : "\\"));

async function withSession<T>(fn: (s: Session) => Promise<T>): Promise<T> {
  const h = await harness();
  try {
    return await fn(await session(h));
  } finally {
    h.close();
  }
}

function only<T extends Session>(s: Session, cls: new (...a: any[]) => T, module: ModuleName): T {
  if (!(s instanceof cls)) fail(`session ${s.id} is ${s.module}; this command is for ${module}`);
  return s as T;
}
const tt = (s: Session) => only(s, TeletypeSession, "teletype");
const ans = (s: Session) => only(s, AnsibleSession, "ansible");

async function main(): Promise<number> {
  const [cmd, ...args] = positionals;
  if (!cmd || opts.help) {
    console.log(USAGE);
    return cmd ? 0 : 1;
  }

  switch (cmd) {
    case "vm": {
      const sub = args[0] ?? "status";
      if (sub === "up") {
        const w = await gitRoot(resolve((opts.worktree as string | undefined) ?? process.cwd())).catch(() => undefined);
        (await connectDaemon(log, w ? [w] : [])).close();
        const st = await vmStatus();
        print(`${st.name}: ${st.status}`, st);
      } else if (sub === "down") await vmDown();
      else if (sub === "destroy") await vmDestroy();
      else if (sub === "status") {
        const st = await vmStatus();
        print(`${st.name}: ${st.status}${st.mounts.length ? ` (mounts: ${st.mounts.join(", ")})` : ""}`, st);
      } else if (sub === "restart-daemon") {
        const st = await vmUp(log);
        await stopDaemon(st);
        (await connectDaemon(log)).close();
        print("ttd restarted", { ok: true, socket: hostSocket(st) });
      } else if (sub === "logs") process.stdout.write(await vmShell(`tail -n 200 ${GUEST_LOG}`));
      else fail(`unknown vm command: ${sub}`);
      return 0;
    }

    case "firmware": {
      const elf = await buildFirmware();
      print(`built ${elf}`, { elf });
      return 0;
    }

    case "build": {
      const h = await harness();
      try {
        const r = await h.build({ clean: Boolean(opts.clean) });
        print(`built ${r.binary}`, r);
      } finally {
        h.close();
      }
      return 0;
    }

    case "start": {
      const h = await harness();
      try {
        const scenes: Record<number, string> = {};
        if (opts.scene) scenes[0] = readFileSync(opts.scene as string, "utf8");
        for (const spec of (opts.slot as string[] | undefined) ?? []) {
          const m = spec.match(/^(\d+)=(.+)$/) ?? fail(`bad --slot ${spec}; expected N=FILE`);
          scenes[Number(m[1])] = readFileSync(m[2], "utf8");
        }
        const s = await h.session({
          scenes: Object.keys(scenes).length ? scenes : undefined,
          sceneSelect: opts.select !== undefined ? int(opts.select, "--select") : undefined,
          preset: opts.preset ? readFileSync(opts.preset as string, "utf8") : undefined,
          nvram: opts.nvram as string | undefined,
          link: opts.link as string | undefined,
          build: opts["no-build"] ? false : true,
          boot: !opts["no-boot"],
          profile: Boolean(opts.profile),
        });
        print(s.id, s.info);
      } finally {
        h.close();
      }
      return 0;
    }

    case "sessions": {
      const h = await harness();
      try {
        const list = await h.sessions();
        const fmt = (s: (typeof list)[number]) =>
          `${s.id}\t${s.module}\t${s.backend}\t${s.rack ? `rack ${s.rack}\t` : ""}${s.worktree}\tstarted ${s.createdAt}`;
        print(list.map(fmt).join("\n") || "no sessions", list);
      } finally {
        h.close();
      }
      return 0;
    }

    case "stop": {
      const h = await harness();
      try {
        if (opts.all) await h.rpc.call("session.closeAll");
        else await (args[0] ? h.attach(args[0]) : session(h)).then((s) => s.close());
      } finally {
        h.close();
      }
      return 0;
    }

    case "advance":
      await withSession((s) => s.advance(int(args[0], "MS")));
      return 0;

    case "state":
      await withSession(async (s) => {
        const st = await s.state();
        const v = (n: number) => n.toFixed(3);
        const { ok: _ok, module: _m, t: _t, cv: _cv, tr: _tr, log_seq: _l, ...rest } = st.raw;
        print(
          `${st.module} t=${st.t}ms\n` +
            `cv: ${st.cv.map((c, i) => `${i + 1}=${v(c)}V`).join(" ")}\n` +
            `tr: ${st.tr.map((t, i) => `${i + 1}=${t ? 1 : 0}`).join(" ")}\n` +
            Object.entries(rest)
              .map(([k, val]) => `${k}: ${typeof val === "object" ? JSON.stringify(val) : val}`)
              .join("\n") +
            `\nlog_seq: ${st.logSeq}`,
          st,
        );
      });
      return 0;

    case "log":
      await withSession(async (s) => {
        const types = opts.type ? ((opts.type as string).split(",") as any) : undefined;
        const entries = await s.log(opts.since === undefined ? 0 : int(opts.since, "--since"), types);
        const fmt = (e: (typeof entries)[number]) =>
          e.type === "cv"
            ? `${e.seq}\t${e.t}ms\tCV ${e.ch} = ${e.volts.toFixed(3)}V (${e.raw})`
            : e.type === "tr"
              ? `${e.seq}\t${e.t}ms\tTR ${e.ch} ${e.high ? "high" : "low"}`
              : `${e.seq}\t${e.t}ms\t${e.type} addr=0x${e.addr.toString(16)} ${Buffer.from(e.data).toString("hex")}`;
        print(entries.map(fmt).join("\n"), entries);
      });
      return 0;

    case "trigger":
      await withSession((s) => s.trigger(int(args[0], "input", 1, 8), { ms: int((opts.ms as string) ?? "10", "--ms") }));
      return 0;

    case "tr-in":
      await withSession((s) => s.trIn(int(args[0], "input", 1, 8), int(args[1], "level", 0, 1) === 1));
      return 0;

    case "button":
      await withSession(async (s) => {
        const name = args[0] ?? fail("button NAME press|release|tap");
        const action = args[1] ?? "tap";
        if (action === "press") await s.button(name, true);
        else if (action === "release") await s.button(name, false);
        else if (action === "tap") await s.pressButton(name, int((opts.ms as string) ?? "100", "--ms"));
        else fail(`unknown button action: ${action}`);
      });
      return 0;

    case "grid":
      await withSession(async (s) => {
        const sub = args[0] ?? "show";
        if (sub === "connect") {
          const [cols, rows] = (args[1] ?? "16x8").split("x").map(Number);
          await s.grid.connect({ cols, rows, varibright: !opts.mono });
        } else if (sub === "disconnect") await s.grid.disconnect();
        else if (sub === "press")
          await s.grid.press(int(args[1], "X"), int(args[2], "Y"), { holdMs: int((opts.ms as string) ?? "50", "--ms") });
        else if (sub === "down" || sub === "up") await s.grid.key(int(args[1], "X"), int(args[2], "Y"), sub === "down");
        else if (sub === "show") {
          const leds = await s.grid.leds();
          if (opts.png) writeFileSync(opts.png as string, leds.png(int((opts.scale as string) ?? "16", "--scale")));
          print(leds.ascii(), { cols: leds.cols, rows: leds.rows, levels: leds.levels });
        } else fail(`unknown grid command: ${sub}`);
      });
      return 0;

    case "arc":
      await withSession(async (s) => {
        const sub = args[0] ?? "show";
        if (sub === "connect") await s.arc.connect({ encoders: args[1] ? int(args[1], "encoders", 2, 4) : 4 });
        else if (sub === "disconnect") await s.arc.disconnect();
        else if (sub === "turn") await s.arc.turn(int(args[1], "N", 0, 3), int(args[2], "DELTA", -10000, 10000));
        else if (sub === "show") {
          const rings = await s.arc.leds();
          print(rings.map((r, i) => `${i}: ${r.map((v) => (v ? v.toString(16) : ".")).join("")}`).join("\n"), rings);
        } else fail(`unknown arc command: ${sub}`);
      });
      return 0;

    case "ii-response":
      await withSession((s) =>
        s.iiResponse(int(args[0], "ADDR", 0, 255), int(args[1], "CMD", 0, 255), Buffer.from(args[2] ?? "", "hex")),
      );
      return 0;

    case "ii-write":
      await withSession(async (s) => {
        const handled = await s.iiWrite(int(args[0], "ADDR", 0, 127), Buffer.from(args[1] ?? "", "hex"));
        print(handled ? "handled" : "no follower at that address", { handled });
      });
      return 0;

    case "ii-read":
      await withSession(async (s) => {
        const data = await s.iiRead(int(args[0], "ADDR", 0, 127), int(args[1], "LEN", 1, 64));
        print(Buffer.from(data).toString("hex"), { data });
      });
      return 0;

    case "raw":
      await withSession(async (s) => {
        const results = await s.execRaw(...args);
        console.log(results.map((r) => JSON.stringify(r)).join("\n"));
      });
      return 0;

    case "type":
      await withSession((s) => tt(s).type(unescape(args.join(" "))));
      return 0;

    case "run":
      await withSession(async (s) => {
        for (const line of args) await tt(s).command(line);
      });
      return 0;

    case "key":
      await withSession((s) => tt(s).key(...args));
      return 0;

    case "in":
      await withSession((s) => tt(s).setIn(float(args[0], "VOLTS")));
      return 0;

    case "param":
      await withSession((s) => tt(s).setParam(float(args[0], "POS")));
      return 0;

    case "screen":
      await withSession(async (s) => {
        const sc = await tt(s).screen();
        if (opts.png) writeFileSync(opts.png as string, sc.png(int((opts.scale as string) ?? "4", "--scale")));
        const human = opts.ascii ? sc.ascii() : sc.lines.map((l, i) => `${i}| ${l}`).join("\n");
        print(human, { lines: sc.lines, png: opts.png ? resolve(opts.png as string) : undefined });
      });
      return 0;

    case "wait-text":
      await withSession(async (s) => {
        const line = await tt(s).waitForText(new RegExp(args[0] ?? fail("wait-text PATTERN")), {
          timeoutMs: int((opts.timeout as string) ?? "5000", "--timeout"),
        });
        print(line, { line });
      });
      return 0;

    case "vars":
      await withSession(async (s) => {
        const vars = await tt(s).vars();
        const { patterns, ...rest } = vars;
        print(
          Object.entries(rest)
            .map(([k, v]) => `${k}: ${Array.isArray(v) ? v.join(" ") : v}`)
            .join("\n") +
            "\n" +
            patterns.map((p, i) => `P${i}: len=${p.len} idx=${p.idx} ${p.val.slice(0, Math.max(p.len, 1)).join(" ")}`).join("\n"),
          vars,
        );
      });
      return 0;

    case "scene-dump":
      await withSession(async (s) => {
        const which = args[0] === undefined || args[0] === "live" ? "live" : int(args[0], "SLOT");
        const text = await tt(s).sceneDump(which);
        print(text, { scene: text });
      });
      return 0;

    case "preset-dump":
      await withSession(async (s) => {
        const preset = await ans(s).presetDump();
        const text = JSON.stringify(preset, null, 2);
        if (opts.out) writeFileSync(opts.out as string, text);
        else console.log(json ? JSON.stringify(preset) : text);
      });
      return 0;

    case "patch":
      await withSession(async (s) => {
        if (args[0] !== "in1") fail("patch in1 on|off");
        await ans(s).patchIn1(args[1] !== "off");
      });
      return 0;

    case "test": {
      const root = await gitRoot(resolve((opts.worktree as string | undefined) ?? process.cwd()));
      const own = join(root, "tests", "e2e");
      if (!args.length && !existsSync(own)) fail(`no tests: ${own} doesn't exist; pass test files`);
      const files = args.length ? args : [join(own, "*.test.ts")];
      const child = spawn(process.execPath, ["--test", "--test-concurrency=4", ...files], {
        stdio: "inherit",
        env: { ...process.env, AVR32_WORKTREE: root, AVR32_HARNESS_BACKEND: backend() },
      });
      return new Promise((r) => child.on("close", (code) => r(code ?? 1)));
    }

    case "perf": {
      const file = resolve(args[0] ?? fail("perf SCENARIO"));
      const mod = await import(pathToFileURL(file).href);
      const scenario: PerfScenario = typeof mod.default === "function" ? { run: mod.default } : (mod.default ?? mod);
      scenario.name ??= basename(file).replace(/\.[jt]s$/, "");
      const result = await runPerf(scenario, {
        worktree: opts.worktree as string | undefined,
        baseline: opts.baseline as string | undefined,
        log,
      });
      print(formatPerf(result, opts.top === undefined ? 20 : int(opts.top, "--top")), result);
      return 0;
    }

    default:
      fail(`unknown command: ${cmd}\n\n${USAGE}`);
  }
}

// exit once piped output has been flushed
const exit = (code: number) => process.stdout.write("", () => process.exit(code));

main().then(exit, (e: Error) => {
  if (json) console.log(JSON.stringify({ error: e.message }));
  else console.error(`avr32-harness: ${e.message}`);
  exit(1);
});
