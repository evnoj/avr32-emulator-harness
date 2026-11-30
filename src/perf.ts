// Deterministic instruction count profiling of firmware scenarios, optionally
// compared against a baseline git ref or worktree.

import { execFile } from "node:child_process";
import { existsSync, mkdirSync, statSync } from "node:fs";
import { join } from "node:path";
import { promisify } from "node:util";
import type { AnsibleOptions } from "./ansible.ts";
import { Harness, type SessionOptions } from "./harness.ts";
import type { ProfileFunction, ProfileReport } from "./protocol.ts";
import type { Session } from "./session.ts";
import type { TeletypeOptions } from "./teletype.ts";
import { gitRoot, type Logger } from "./vm.ts";

const execFileP = promisify(execFile);
const git = async (cwd: string, ...args: string[]) => (await execFileP("git", ["-C", cwd, ...args])).stdout.trim();

export interface PerfScenario {
  name?: string;
  session?: SessionOptions & TeletypeOptions & AnsibleOptions;
  // receives the module's session class (TeletypeSession, AnsibleSession)
  run(s: any): Promise<void>;
}

export interface PerfRun {
  worktree: string;
  // set when the baseline was given as a git ref
  ref?: string;
  report: ProfileReport;
}

export interface PerfResult {
  scenario: string;
  current: PerfRun;
  baseline?: PerfRun;
}

export interface PerfOptions {
  worktree?: string;
  // git ref or worktree path to compare against
  baseline?: string;
  log?: Logger;
}

// A worktree checked out at ref, cached under the repo's git dir.
export async function baselineWorktree(worktree: string, ref: string, log?: Logger): Promise<string> {
  if (existsSync(ref) && statSync(ref).isDirectory()) return gitRoot(ref);
  const sha = await git(worktree, "rev-parse", "--verify", `${ref}^{commit}`);
  const commonDir = await git(worktree, "rev-parse", "--path-format=absolute", "--git-common-dir");
  const dir = join(commonDir, "avr32-harness", "baselines", sha.slice(0, 12));
  if (!existsSync(join(dir, "libavr32", "src"))) {
    log?.(`checking out baseline ${ref} (${sha.slice(0, 12)}) in ${dir}`);
    mkdirSync(join(commonDir, "avr32-harness", "baselines"), { recursive: true });
    if (!existsSync(dir)) await git(worktree, "worktree", "add", "--detach", dir, sha);
    const ref_ = join(worktree, "libavr32");
    const reference = existsSync(join(ref_, ".git")) ? ["--reference", ref_] : [];
    await git(dir, "submodule", "update", "--init", ...reference, "libavr32");
  }
  return dir;
}

// the emulator is always built from this harness, so baselines use the same
// mock hardware (and baselines that predate the harness work)
async function profile(worktree: string, scenario: PerfScenario, log?: Logger) {
  const h = await Harness.connect({ worktree, log, backend: "native" });
  try {
    const s = await h.session({ ...scenario.session, profile: true, build: true });
    try {
      await scenario.run(s);
    } catch (e) {
      await s.close();
      throw e;
    }
    return await s.finishProfile();
  } finally {
    h.close();
  }
}

export async function runPerf(scenario: PerfScenario, opts: PerfOptions = {}): Promise<PerfResult> {
  const worktree = await gitRoot(opts.worktree ?? process.cwd());
  const name = scenario.name ?? "scenario";
  opts.log?.(`profiling ${name} on ${worktree}`);
  const current: PerfRun = { worktree, report: await profile(worktree, scenario, opts.log) };
  let baseline: PerfRun | undefined;
  if (opts.baseline) {
    const dir = await baselineWorktree(worktree, opts.baseline, opts.log);
    const isRef = !existsSync(opts.baseline);
    opts.log?.(`profiling ${name} on baseline ${dir}`);
    baseline = { worktree: dir, ref: isRef ? opts.baseline : undefined, report: await profile(dir, scenario, opts.log) };
  }
  return { scenario: name, current, baseline };
}

const num = (n: number) => n.toLocaleString("en-US");
const pct = (cur: number, base: number) =>
  base === 0 ? (cur === 0 ? "0.0%" : "new") : `${cur >= base ? "+" : ""}${(((cur - base) / base) * 100).toFixed(1)}%`;
const key = (f: ProfileFunction) => `${f.file}:${f.name}`;

export function formatPerf(r: PerfResult, top = 20): string {
  const out: string[] = [];
  const cur = r.current.report;
  const base = r.baseline?.report;
  out.push(`scenario: ${r.scenario}`);
  out.push(`instructions (x86-64, deterministic; relative measure, not AVR32 cycles)`);
  if (base) out.push(`baseline: ${r.baseline!.ref ?? r.baseline!.worktree}`);
  const pad = (s: string, n: number) => s.padStart(n);
  const header = base
    ? `  ${"".padEnd(12)}${pad("current", 16)}${pad("baseline", 16)}${pad("change", 10)}`
    : `  ${"".padEnd(12)}${pad("current", 16)}`;
  out.push(header);
  for (const k of ["total", "events", "interrupts", "boot"] as const) {
    const line = `  ${k.padEnd(12)}${pad(num(cur[k]), 16)}`;
    out.push(base ? `${line}${pad(num(base[k]), 16)}${pad(pct(cur[k], base[k]), 10)}` : line);
  }

  if (base) {
    const baseMap = new Map(base.functions.map((f) => [key(f), f]));
    const curMap = new Map(cur.functions.map((f) => [key(f), f]));
    const keys = new Set([...baseMap.keys(), ...curMap.keys()]);
    const deltas = [...keys]
      .map((k) => {
        const c = curMap.get(k);
        const b = baseMap.get(k);
        return { k, name: (c ?? b)!.name, file: (c ?? b)!.file, cur: c?.self ?? 0, base: b?.self ?? 0 };
      })
      .filter((d) => d.cur !== d.base)
      .sort((a, b) => Math.abs(b.cur - b.base) - Math.abs(a.cur - a.base))
      .slice(0, top);
    out.push("");
    out.push(deltas.length ? "largest changes in self instructions:" : "no per-function changes");
    for (const d of deltas) {
      const delta = d.cur - d.base;
      out.push(
        `  ${(delta > 0 ? "+" : "") + num(delta)}`.padEnd(16) +
          `${pct(d.cur, d.base).padStart(8)}  ${d.name} (${d.file})`,
      );
    }
  }

  out.push("");
  out.push("top functions by inclusive instructions:");
  for (const f of cur.functions.slice(0, top)) {
    out.push(`  ${num(f.inclusive).padStart(14)} incl ${num(f.self).padStart(12)} self  ${f.name} (${f.file})`);
  }
  return out.join("\n");
}
