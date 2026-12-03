// Deterministic instruction count profiling of firmware scenarios on the
// native backend, optionally compared against a baseline binary.

import type { AnsibleOptions } from "./ansible.ts";
import { Harness, type InstanceOptions } from "./harness.ts";
import type { ProfileFunction, ProfileReport } from "./protocol.ts";
import type { Logger } from "./runtime.ts";
import type { TeletypeOptions } from "./teletype.ts";

export interface PerfScenario {
  name?: string;
  instance?: InstanceOptions & TeletypeOptions & AnsibleOptions;
  // receives the module's instance class (TeletypeInstance, AnsibleInstance)
  run(i: any): Promise<void>;
}

export interface PerfRun {
  // the native binary profiled, relative to the artifact directory
  artifact: string;
  report: ProfileReport;
}

export interface PerfResult {
  scenario: string;
  current: PerfRun;
  baseline?: PerfRun;
}

export interface PerfOptions {
  // artifact directory (default: as Harness.connect)
  artifacts?: string;
  // the native binary to profile, relative to the artifact directory
  artifact: string;
  // another native binary to compare against, e.g. one built from an older
  // commit. Building it is the caller's job.
  baseline?: string;
  log?: Logger;
}

async function profile(artifact: string, scenario: PerfScenario, opts: PerfOptions): Promise<PerfRun> {
  const h = await Harness.connect({ artifacts: opts.artifacts, log: opts.log });
  try {
    opts.log?.(`profiling ${scenario.name ?? "scenario"} on ${artifact}`);
    const i = await h.instance({ ...scenario.instance, artifact, profile: true });
    try {
      await scenario.run(i);
    } catch (e) {
      await i.close();
      throw e;
    }
    return { artifact, report: await i.finishProfile() };
  } finally {
    h.close();
  }
}

export async function runPerf(scenario: PerfScenario, opts: PerfOptions): Promise<PerfResult> {
  const current = await profile(opts.artifact, scenario, opts);
  const baseline = opts.baseline ? await profile(opts.baseline, scenario, opts) : undefined;
  return { scenario: scenario.name ?? "scenario", current, baseline };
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
  out.push(`binary: ${r.current.artifact}`);
  if (base) out.push(`baseline: ${r.baseline!.artifact}`);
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
