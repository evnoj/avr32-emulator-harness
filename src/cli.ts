// tt-harness: command line interface to the teletype emulator harness.

import { spawn } from "node:child_process";
import { readFileSync, writeFileSync } from "node:fs";
import { basename, join, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { parseArgs } from "node:util";
import { Harness } from "./harness.ts";
import { formatPerf, runPerf, type PerfScenario } from "./perf.ts";
import type { Session } from "./session.ts";
import { GUEST_LOG } from "./protocol.ts";
import { connectDaemon, gitRoot, hostSocket, stopDaemon, vmDestroy, vmDown, vmShell, vmStatus, vmUp } from "./vm.ts";

const USAGE = `usage: tt-harness <command> [options]

VM and daemon:
  vm up | down | status | destroy     manage the lima VM
  vm restart-daemon                   restart ttd (after changing harness/src)
  vm logs                             show the ttd log
  build [--clean]                     build the emulator for the worktree

Sessions (an emulated teletype; persists between commands):
  start [--scene FILE] [--slot N=FILE]... [--select N] [--nvram PATH] [--no-build] [--no-boot]
                                      start a session; prints its id
  sessions                            list sessions
  stop [ID] | stop --all              close sessions

Input (act on the latest session, or -s ID):
  type TEXT...                        type text ("\\n" = enter)
  run LINE...                         type each line + enter (live mode command)
  key CHORD...                        press chords: enter, esc, ctrl-s, alt-shift-p, shift-f1, capslock-x
  advance MS                          advance virtual time
  trigger N [--ms MS]                 pulse trigger input N (1-8)
  tr-in N 0|1                         set trigger input N
  in VOLTS                            set the IN jack (0-10)
  param POS                           set the PARAM knob (0-1)
  button press|release|tap            front panel button
  ii-response ADDR CMD HEX            canned i2c follower reply

Output:
  screen [--png FILE] [--ascii] [--scale N]   screen text (and optionally image)
  state                               time, mode, CV volts, TR states
  vars                                scene variables and patterns
  log [--since SEQ] [--type cv,tr,ii_tx,ii_rx]  output change log
  scene-dump [live|SLOT]              scene in text format
  wait-text PATTERN [--timeout MS]    advance until a screen line matches (regex)
  raw CMD...                          raw emulator protocol commands

Testing:
  test [FILES...]                     run node:test e2e tests (default: harness/tests)
  perf SCENARIO [--baseline REF|PATH] [--top N]
                                      profile a scenario module (see harness/perf/) under
                                      callgrind; compare with a git ref or worktree

Options:
  -s, --session ID     session to act on (default: most recently started)
  -w, --worktree PATH  firmware worktree (default: git root of cwd)
  --json               machine readable output
`;

const { values: opts, positionals } = parseArgs({
  allowPositionals: true,
  strict: false,
  options: {
    session: { type: "string", short: "s" },
    worktree: { type: "string", short: "w" },
    json: { type: "boolean" },
    help: { type: "boolean", short: "h" },
    scene: { type: "string" },
    slot: { type: "string", multiple: true },
    select: { type: "string" },
    nvram: { type: "string" },
    "no-build": { type: "boolean" },
    "no-boot": { type: "boolean" },
    clean: { type: "boolean" },
    all: { type: "boolean" },
    ms: { type: "string" },
    png: { type: "string" },
    ascii: { type: "boolean" },
    scale: { type: "string" },
    since: { type: "string" },
    type: { type: "string" },
    timeout: { type: "string" },
    baseline: { type: "string" },
    top: { type: "string" },
  },
});

const json = Boolean(opts.json);
const log = (msg: string) => process.stderr.write(`tt-harness: ${msg}\n`);

function print(human: string, data: unknown) {
  console.log(json ? JSON.stringify(data, (_k, v) => (v instanceof Uint8Array ? Buffer.from(v).toString("hex") : v)) : human);
}

function fail(msg: string): never {
  throw new Error(msg);
}

function int(arg: string | undefined, what: string, min = 0, max = Number.MAX_SAFE_INTEGER): number {
  const n = Number(arg);
  if (arg === undefined || arg === "" || !Number.isInteger(n) || n < min || n > max)
    fail(`expected ${what} (integer ${min}-${max}), got ${JSON.stringify(arg)}`);
  return n;
}

function float(arg: string | undefined, what: string): number {
  const n = Number(arg);
  if (arg === undefined || arg === "" || !Number.isFinite(n)) fail(`expected ${what} (number), got ${JSON.stringify(arg)}`);
  return n;
}

async function harness(): Promise<Harness> {
  return Harness.connect({ worktree: opts.worktree as string | undefined, log });
}

async function session(h: Harness): Promise<Session> {
  const id = (opts.session as string | undefined) ?? process.env.TT_SESSION;
  if (id) return h.attach(id);
  const all = await h.sessions();
  const mine = all.filter((s) => s.worktree === h.worktree);
  const latest = (mine.length ? mine : all).sort((a, b) => a.createdAt.localeCompare(b.createdAt)).at(-1);
  if (!latest) fail("no sessions; start one with `tt-harness start`");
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
        const rpc = await connectDaemon(log);
        rpc.close();
        const st = await vmStatus();
        print(`${st.name}: ${st.status}`, st);
      } else if (sub === "down") {
        await vmDown();
      } else if (sub === "destroy") {
        await vmDestroy();
      } else if (sub === "status") {
        const st = await vmStatus();
        print(`${st.name}: ${st.status}${st.mounts.length ? ` (mounts: ${st.mounts.join(", ")})` : ""}`, st);
      } else if (sub === "restart-daemon") {
        const st = await vmUp(log);
        await stopDaemon(st);
        (await connectDaemon(log)).close();
        print("ttd restarted", { ok: true, socket: hostSocket(st) });
      } else if (sub === "logs") {
        process.stdout.write(await vmShell(`tail -n 200 ${GUEST_LOG}`));
      } else fail(`unknown vm command: ${sub}`);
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
          scenes,
          sceneSelect: opts.select !== undefined ? Number(opts.select) : undefined,
          nvram: opts.nvram as string | undefined,
          build: opts["no-build"] ? false : true,
          boot: !opts["no-boot"],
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
        print(list.map((s) => `${s.id}\t${s.worktree}\tstarted ${s.createdAt}`).join("\n") || "no sessions", list);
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

    case "type":
      await withSession((s) => s.type(unescape(args.join(" "))));
      return 0;

    case "run":
      await withSession(async (s) => {
        for (const line of args) await s.command(line);
      });
      return 0;

    case "key":
      await withSession((s) => s.key(...args));
      return 0;

    case "advance":
      await withSession((s) => s.advance(int(args[0], "MS")));
      return 0;

    case "trigger":
      await withSession((s) => s.trigger(int(args[0], "input", 1, 8), { ms: int((opts.ms as string) ?? "10", "--ms") }));
      return 0;

    case "tr-in":
      await withSession((s) => s.trIn(int(args[0], "input", 1, 8), int(args[1], "level", 0, 1) === 1));
      return 0;

    case "in":
      await withSession((s) => s.setIn(float(args[0], "VOLTS")));
      return 0;

    case "param":
      await withSession((s) => s.setParam(float(args[0], "POS")));
      return 0;

    case "button":
      await withSession(async (s) => {
        const a = args[0] ?? "tap";
        if (a === "press") await s.button(true);
        else if (a === "release") await s.button(false);
        else if (a === "tap") await s.pressButton();
        else fail(`unknown button action: ${a}`);
      });
      return 0;

    case "ii-response":
      await withSession((s) =>
        s.iiResponse(int(args[0], "ADDR", 0, 255), int(args[1], "CMD", 0, 255), Buffer.from(args[2] ?? "", "hex")),
      );
      return 0;

    case "screen":
      await withSession(async (s) => {
        const sc = await s.screen();
        if (opts.png) writeFileSync(opts.png as string, sc.png(Number(opts.scale ?? 4)));
        const human = opts.ascii ? sc.ascii() : sc.lines.map((l, i) => `${i}| ${l}`).join("\n");
        print(human, { lines: sc.lines, png: opts.png ? resolve(opts.png as string) : undefined });
      });
      return 0;

    case "state":
      await withSession(async (s) => {
        const st = await s.state();
        const v = (n: number) => n.toFixed(3);
        print(
          `t=${st.t}ms mode=${st.mode}\n` +
            `cv: ${st.cv.map((c, i) => `${i + 1}=${v(c)}V`).join(" ")}\n` +
            `tr: ${st.tr.map((t, i) => `${i + 1}=${t ? 1 : 0}`).join(" ")}\n` +
            `tr in: ${st.trIn.map((t) => (t ? 1 : 0)).join("")} in=${st.adc.in} param=${st.adc.param}` +
            ` button=${st.buttonPressed ? "down" : "up"} event_drops=${st.eventDrops} log_seq=${st.logSeq}`,
          st,
        );
      });
      return 0;

    case "vars":
      await withSession(async (s) => {
        const vars = await s.vars();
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

    case "log":
      await withSession(async (s) => {
        const types = opts.type ? ((opts.type as string).split(",") as any) : undefined;
        const entries = await s.log(int((opts.since as string) ?? "0", "--since"), types);
        const fmt = (e: (typeof entries)[number]) =>
          e.type === "cv"
            ? `${e.seq}\t${e.t}ms\tCV ${e.ch} = ${e.volts.toFixed(3)}V (${e.raw})`
            : e.type === "tr"
              ? `${e.seq}\t${e.t}ms\tTR ${e.ch} ${e.high ? "high" : "low"}`
              : `${e.seq}\t${e.t}ms\t${e.type} addr=0x${e.addr.toString(16)} ${Buffer.from(e.data).toString("hex")}`;
        print(entries.map(fmt).join("\n"), entries);
      });
      return 0;

    case "scene-dump":
      await withSession(async (s) => {
        const which = args[0] === undefined || args[0] === "live" ? "live" : int(args[0], "SLOT");
        const text = await s.sceneDump(which);
        print(text, { scene: text });
      });
      return 0;

    case "wait-text":
      await withSession(async (s) => {
        const line = await s.waitForText(new RegExp(args[0] ?? fail("wait-text PATTERN")), {
          timeoutMs: Number(opts.timeout ?? 5000),
        });
        print(line, { line });
      });
      return 0;

    case "raw":
      await withSession(async (s) => {
        const results = await s.execRaw(...args);
        console.log(results.map((r) => JSON.stringify(r)).join("\n"));
      });
      return 0;

    case "test": {
      const root = await gitRoot(resolve((opts.worktree as string | undefined) ?? process.cwd()));
      const files = args.length ? args : [join(root, "harness", "tests", "*.test.ts")];
      const child = spawn(process.execPath, ["--test", "--test-concurrency=4", ...files], {
        stdio: "inherit",
        env: { ...process.env, TT_WORKTREE: root },
      });
      return new Promise((r) => child.on("close", (code) => r(code ?? 1)));
    }

    case "perf": {
      const file = resolve(args[0] ?? fail("perf SCENARIO"));
      const mod = await import(pathToFileURL(file).href);
      const scenario: PerfScenario =
        typeof mod.default === "function" ? { run: mod.default } : (mod.default ?? mod);
      scenario.name ??= basename(file).replace(/\.[jt]s$/, "");
      const result = await runPerf(scenario, {
        worktree: opts.worktree as string | undefined,
        baseline: opts.baseline as string | undefined,
        log,
      });
      print(formatPerf(result, Number(opts.top ?? 20)), result);
      return 0;
    }

    default:
      fail(`unknown command: ${cmd}\n\n${USAGE}`);
  }
}

main().then(
  (code) => process.exit(code),
  (e: Error) => {
    if (json) console.log(JSON.stringify({ error: e.message }));
    else console.error(`tt-harness: ${e.message}`);
    process.exit(1);
  },
);
