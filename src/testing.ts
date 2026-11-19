// Helpers for node:test end-to-end tests.

import { after, before } from "node:test";
import type { AnsibleOptions, AnsibleSession } from "./ansible.ts";
import { Harness, type SessionOptions } from "./harness.ts";
import type { Session } from "./session.ts";
import type { TeletypeOptions, TeletypeSession } from "./teletype.ts";

export interface UseHarnessOptions {
  // default firmware worktree (default: AVR32_WORKTREE, set by
  // `avr32-harness test`, else the git root of the cwd)
  worktree?: string;
  // other worktrees sessions will use (e.g. for racks), mounted up front
  worktrees?: (string | undefined)[];
}

// Connects once per test file (or describe block) and closes its sessions
// afterwards.
export function useHarness(opts: UseHarnessOptions = {}) {
  let h: Harness | undefined;
  const sessions: Session[] = [];
  before(async () => {
    h = await Harness.connect({
      worktree: opts.worktree ?? process.env.AVR32_WORKTREE,
      worktrees: opts.worktrees?.filter((w): w is string => Boolean(w)),
    });
  });
  after(async () => {
    await Promise.all(sessions.map((s) => s.close()));
    h?.close();
  });
  const track = <T extends Session>(s: T): T => {
    sessions.push(s);
    return s;
  };
  return {
    harness: () => h!,
    session: async (o?: SessionOptions & TeletypeOptions & AnsibleOptions) => track(await h!.session(o)),
    teletype: async (o?: SessionOptions & TeletypeOptions): Promise<TeletypeSession> => track(await h!.teletype(o)),
    ansible: async (o?: SessionOptions & AnsibleOptions): Promise<AnsibleSession> => track(await h!.ansible(o)),
  };
}
