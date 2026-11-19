import { after, before } from "node:test";
import { Harness, type Session, type SessionOptions } from "../src/index.ts";

// Connects once per test file and closes sessions after each file.
export function useHarness(): {
  harness: () => Harness;
  session: (opts?: SessionOptions) => Promise<Session>;
} {
  let h: Harness | undefined;
  const sessions: Session[] = [];
  before(async () => {
    h = await Harness.connect({ worktree: process.env.TT_WORKTREE });
    await h.build();
  });
  after(async () => {
    await Promise.all(sessions.map((s) => s.close()));
    h?.close();
  });
  return {
    harness: () => h!,
    session: async (opts) => {
      const s = await h!.session(opts);
      sessions.push(s);
      return s;
    },
  };
}

// Builds a scene file from scripts keyed by name ("1"-"9", "A"-"F", "M", "I").
export function scene(scripts: Record<string, string[]>, description = "TEST SCENE"): string {
  const parts = [description, ""];
  for (const [name, lines] of Object.entries(scripts)) parts.push(`#${name}`, ...lines, "");
  return parts.join("\n");
}
