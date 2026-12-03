// avr32-harness: command line interface to the monome module emulator harness.

import { readFileSync, writeFileSync } from "node:fs";
import { basename, resolve } from "node:path";
import { parseArgs } from "node:util";
import { pathToFileURL } from "node:url";
import { AnsibleInstance } from "./ansible.ts";
import { defaultBackend, Harness } from "./harness.ts";
import type { Instance } from "./instance.ts";
import { formatPerf, runPerf, type PerfScenario } from "./perf.ts";
import { ARTIFACT_EXT, BACKENDS, MODULES, type Backend, type ModuleName } from "./protocol.ts";
import { containerDown, containerLogs, containerStatus } from "./runtime.ts";
import { TeletypeInstance } from "./teletype.ts";

const USAGE = `usage: avr32-harness <command> [options]

Emulated monome modules (teletype, ansible) for testing firmware without hardware.
The harness runs built firmware from an artifact directory; it never builds.
See README.md for what goes in that directory.

An instance is one running module. Every instance is in a rack, which shares an
i2c bus and a clock; an instance started alone is a rack of one. Instances
persist between commands, in a container that belongs to the artifact directory.

Instances:
  start ARTIFACT|MODULE [--name NAME] [--rack RACK] [--nvram FILE] [--no-boot] [--profile]
        teletype: [--scene FILE] [--slot N=FILE]... [--select N]
        ansible:  [--preset FILE]
                                      start an instance; prints its id. ARTIFACT is a
                                      file in the artifact directory (teletype.native,
                                      teletype.elf); a bare MODULE picks the one for
                                      --backend. --rack joins (or creates) a rack.
  instances | racks                   list what is running
  stop [ID|NAME] | stop -r RACK | stop --all
                                      close instances

Any module (acts on -i ID|NAME; if omitted, on the only running instance):
  advance MS                          advance virtual time, for the whole rack
                                      (-r RACK, or the rack of the instance)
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
  nvram-save FILE                     write the NVRAM image to a file
  raw CMD...                          raw emulator protocol commands

teletype:
  type TEXT... | run LINE... | key CHORD...   keyboard (see README: Keys)
  screen [--png FILE] [--ascii] [--scale N]   | wait-text PATTERN [--timeout MS]
  in VOLTS | param POS                IN jack (0-10), PARAM knob (0-1)
  vars | scene-dump [live|SLOT]

ansible:
  preset-dump [--out FILE]            all app state as preset JSON
  patch in1 on|off                    cable in IN1 (external clock)

Container:
  status                              the container serving the artifact directory
  down                                stop it, ending its instances
  logs                                the daemon's log

Performance (native backend):
  perf SCENARIO [--artifact FILE] [--baseline FILE] [--top N]
                                      profile a scenario module under callgrind;
                                      --baseline compares with another native binary

Options:
  --artifacts DIR      artifact directory (default: $AVR32_HARNESS_ARTIFACTS, else
                       build/harness)
  --backend native|avr32  which artifact a bare MODULE means (default:
                       $AVR32_HARNESS_BACKEND, else native): MODULE.native is the
                       firmware compiled for Linux against mock hardware (fast);
                       MODULE.elf is the real AVR32 build, run instruction by
                       instruction (slower, faithful timing)
  -i, --instance REF   instance to act on, by id or name ($AVR32_HARNESS_INSTANCE)
  -r, --rack REF       rack to act on, by id or name
  --json               machine readable output

The container tool is $CONTAINER_TOOL (default docker).
`;

const { values: opts, positionals } = parseArgs({
  allowPositionals: true,
  strict: false,
  options: {
    instance: { type: "string", short: "i" },
    rack: { type: "string", short: "r" },
    artifacts: { type: "string" },
    artifact: { type: "string" },
    backend: { type: "string" },
    name: { type: "string" },
    json: { type: "boolean" },
    help: { type: "boolean", short: "h" },
    scene: { type: "string" },
    slot: { type: "string", multiple: true },
    select: { type: "string" },
    preset: { type: "string" },
    nvram: { type: "string" },
    "no-boot": { type: "boolean" },
    profile: { type: "boolean" },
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
const artifacts = opts.artifacts as string | undefined;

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
  return Harness.connect({ artifacts, backend: backend(), log });
}

// The instance a command acts on. Without -i it must be unambiguous: guessing
// between the modules of a rack would act on the wrong one.
async function instance(h: Harness): Promise<Instance> {
  const ref = (opts.instance as string | undefined) ?? process.env.AVR32_HARNESS_INSTANCE;
  if (ref) return h.attach(ref);
  const all = await h.instances();
  if (!all.length) fail("no instances; start one with `avr32-harness start`");
  if (all.length > 1)
    fail(`${all.length} instances are running; pick one with -i: ${all.map((i) => i.name ?? i.id).join(", ")}`);
  return h.attach(all[0].id);
}

// "\n", "\t" and "\\" escapes in typed text
const unescape = (s: string) => s.replace(/\\([nt\\])/g, (_m, c) => (c === "n" ? "\n" : c === "t" ? "\t" : "\\"));

async function withHarness<T>(fn: (h: Harness) => Promise<T>): Promise<T> {
  const h = await harness();
  try {
    return await fn(h);
  } finally {
    h.close();
  }
}

const withInstance = <T>(fn: (s: Instance) => Promise<T>): Promise<T> => withHarness(async (h) => fn(await instance(h)));

function only<T extends Instance>(s: Instance, cls: new (...a: any[]) => T, module: ModuleName): T {
  if (!(s instanceof cls)) fail(`instance ${s.id} is ${s.module}; this command is for ${module}`);
  return s as T;
}
const tt = (s: Instance) => only(s, TeletypeInstance, "teletype");
const ans = (s: Instance) => only(s, AnsibleInstance, "ansible");

async function main(): Promise<number> {
  const [cmd, ...args] = positionals;
  if (!cmd || opts.help) {
    console.log(USAGE);
    return cmd ? 0 : 1;
  }

  switch (cmd) {
    case "status": {
      const st = await containerStatus(artifacts);
      print(`${st.name}: ${st.running ? `running on 127.0.0.1:${st.port}` : "not running"}\nartifacts: ${st.artifacts}\nimage: ${st.image}`, st);
      return 0;
    }

    case "down": {
      const stopped = await containerDown(artifacts);
      print(stopped ? "stopped" : "not running", { stopped });
      return 0;
    }

    case "logs":
      process.stdout.write(await containerLogs(artifacts));
      return 0;

    case "start":
      await withHarness(async (h) => {
        const what = args[0] ?? fail(`start ARTIFACT|MODULE; artifacts here: ${h.listArtifacts().join(", ") || "none"}`);
        const artifact = (MODULES as string[]).includes(what) ? `${what}.${ARTIFACT_EXT[backend()]}` : what;
        const scenes: Record<number, string> = {};
        if (opts.scene) scenes[0] = readFileSync(opts.scene as string, "utf8");
        for (const spec of (opts.slot as string[] | undefined) ?? []) {
          const m = spec.match(/^(\d+)=(.+)$/) ?? fail(`bad --slot ${spec}; expected N=FILE`);
          scenes[Number(m[1])] = readFileSync(m[2], "utf8");
        }
        const s = await h.instance({
          artifact,
          name: opts.name as string | undefined,
          rack: opts.rack as string | undefined,
          scenes: Object.keys(scenes).length ? scenes : undefined,
          sceneSelect: opts.select !== undefined ? int(opts.select, "--select") : undefined,
          preset: opts.preset ? readFileSync(opts.preset as string, "utf8") : undefined,
          nvram: opts.nvram as string | undefined,
          boot: !opts["no-boot"],
          profile: Boolean(opts.profile),
        });
        print(s.name ?? s.id, s.info);
      });
      return 0;

    case "instances":
      await withHarness(async (h) => {
        const list = await h.instances();
        const fmt = (s: (typeof list)[number]) =>
          `${s.id}\t${s.name ?? "-"}\t${s.module}\t${s.backend}\track ${s.rack}\t${s.artifact}\tstarted ${s.createdAt}`;
        print(list.map(fmt).join("\n") || "no instances", list);
      });
      return 0;

    case "racks":
      await withHarness(async (h) => {
        const list = await h.racks();
        print(list.map((r) => `${r.id}\t${r.name ?? "-"}\t${r.instances.join(" ")}`).join("\n") || "no racks", list);
      });
      return 0;

    case "stop":
      await withHarness(async (h) => {
        if (opts.all) await h.closeAll();
        else if (opts.rack) await (await h.attachRack(opts.rack as string)).close();
        else await (args[0] ? await h.attach(args[0]) : await instance(h)).close();
      });
      return 0;

    case "advance":
      await withHarness(async (h) => {
        const ms = int(args[0], "MS");
        const rack = opts.rack ? await h.attachRack(opts.rack as string) : await h.attachRack((await instance(h)).rack);
        await rack.advance(ms);
      });
      return 0;

    case "nvram-save":
      await withInstance((s) => s.nvramSave(args[0] ?? fail("nvram-save FILE")));
      return 0;

    case "state":
      await withInstance(async (s) => {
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
      await withInstance(async (s) => {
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
      await withInstance((s) => s.trigger(int(args[0], "input", 1, 8), { ms: int((opts.ms as string) ?? "10", "--ms") }));
      return 0;

    case "tr-in":
      await withInstance((s) => s.trIn(int(args[0], "input", 1, 8), int(args[1], "level", 0, 1) === 1));
      return 0;

    case "button":
      await withInstance(async (s) => {
        const name = args[0] ?? fail("button NAME press|release|tap");
        const action = args[1] ?? "tap";
        if (action === "press") await s.button(name, true);
        else if (action === "release") await s.button(name, false);
        else if (action === "tap") await s.pressButton(name, int((opts.ms as string) ?? "100", "--ms"));
        else fail(`unknown button action: ${action}`);
      });
      return 0;

    case "grid":
      await withInstance(async (s) => {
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
      await withInstance(async (s) => {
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
      await withInstance((s) =>
        s.iiResponse(int(args[0], "ADDR", 0, 255), int(args[1], "CMD", 0, 255), Buffer.from(args[2] ?? "", "hex")),
      );
      return 0;

    case "ii-write":
      await withInstance(async (s) => {
        const handled = await s.iiWrite(int(args[0], "ADDR", 0, 127), Buffer.from(args[1] ?? "", "hex"));
        print(handled ? "handled" : "no follower at that address", { handled });
      });
      return 0;

    case "ii-read":
      await withInstance(async (s) => {
        const data = await s.iiRead(int(args[0], "ADDR", 0, 127), int(args[1], "LEN", 1, 64));
        print(Buffer.from(data).toString("hex"), { data });
      });
      return 0;

    case "raw":
      await withInstance(async (s) => {
        const results = await s.execRaw(...args);
        console.log(results.map((r) => JSON.stringify(r)).join("\n"));
      });
      return 0;

    case "type":
      await withInstance((s) => tt(s).type(unescape(args.join(" "))));
      return 0;

    case "run":
      await withInstance(async (s) => {
        for (const line of args) await tt(s).command(line);
      });
      return 0;

    case "key":
      await withInstance((s) => tt(s).key(...args));
      return 0;

    case "in":
      await withInstance((s) => tt(s).setIn(float(args[0], "VOLTS")));
      return 0;

    case "param":
      await withInstance((s) => tt(s).setParam(float(args[0], "POS")));
      return 0;

    case "screen":
      await withInstance(async (s) => {
        const sc = await tt(s).screen();
        if (opts.png) writeFileSync(opts.png as string, sc.png(int((opts.scale as string) ?? "4", "--scale")));
        const human = opts.ascii ? sc.ascii() : sc.lines.map((l, i) => `${i}| ${l}`).join("\n");
        print(human, { lines: sc.lines, png: opts.png ? resolve(opts.png as string) : undefined });
      });
      return 0;

    case "wait-text":
      await withInstance(async (s) => {
        const line = await tt(s).waitForText(new RegExp(args[0] ?? fail("wait-text PATTERN")), {
          timeoutMs: int((opts.timeout as string) ?? "5000", "--timeout"),
        });
        print(line, { line });
      });
      return 0;

    case "vars":
      await withInstance(async (s) => {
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
      await withInstance(async (s) => {
        const which = args[0] === undefined || args[0] === "live" ? "live" : int(args[0], "SLOT");
        const text = await tt(s).sceneDump(which);
        print(text, { scene: text });
      });
      return 0;

    case "preset-dump":
      await withInstance(async (s) => {
        const preset = await ans(s).presetDump();
        const text = JSON.stringify(preset, null, 2);
        if (opts.out) writeFileSync(opts.out as string, text);
        else console.log(json ? JSON.stringify(preset) : text);
      });
      return 0;

    case "patch":
      await withInstance(async (s) => {
        if (args[0] !== "in1") fail("patch in1 on|off");
        await ans(s).patchIn1(args[1] !== "off");
      });
      return 0;

    case "perf": {
      const file = resolve(args[0] ?? fail("perf SCENARIO"));
      const mod = await import(pathToFileURL(file).href);
      const scenario: PerfScenario = typeof mod.default === "function" ? { run: mod.default } : (mod.default ?? mod);
      scenario.name ??= basename(file).replace(/\.[jt]s$/, "");
      const result = await runPerf(scenario, {
        artifacts,
        artifact: (opts.artifact as string | undefined) ?? fail("perf SCENARIO --artifact FILE (a native binary in the artifact directory)"),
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
