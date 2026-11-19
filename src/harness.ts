import { resolve } from "node:path";
import type { BuildResult, SessionCreateParams, SessionInfo } from "./protocol.ts";
import type { RpcClient } from "./rpc.ts";
import { Session } from "./session.ts";
import { connectDaemon, gitRoot, vmStatus, type Logger } from "./vm.ts";

export interface ConnectOptions {
  // firmware worktree to build and run (defaults to the git root of the cwd)
  worktree?: string;
  // worktree whose harness/emu sources build the emulator (default: worktree)
  emuWorktree?: string;
  log?: Logger;
}

export interface SessionOptions {
  // scene slot -> scene text (teletype scene file format), loaded into flash before boot
  scenes?: Record<number, string>;
  // shorthand for scenes: {0: scene}
  scene?: string;
  // flash slot to boot into
  sceneSelect?: number;
  // path of a raw NVRAM image (must be inside the mounted repo)
  nvram?: string;
  // rebuild the emulator before starting (default: only for the first session)
  build?: boolean;
  // set false to create the session without booting; send "boot" yourself
  boot?: boolean;
  // run under callgrind (much slower); end with session.finishProfile()
  profile?: boolean;
}

export class Harness {
  readonly worktree: string;
  readonly emuWorktree: string | undefined;
  readonly rpc: RpcClient;
  private built = false;

  private constructor(rpc: RpcClient, worktree: string, emuWorktree?: string) {
    this.rpc = rpc;
    this.worktree = worktree;
    this.emuWorktree = emuWorktree;
  }

  // Starts the VM and daemon if needed and connects.
  static async connect(opts: ConnectOptions = {}): Promise<Harness> {
    const worktree = await gitRoot(resolve(opts.worktree ?? process.cwd()));
    const emuWorktree = opts.emuWorktree ? await gitRoot(resolve(opts.emuWorktree)) : undefined;
    const rpc = await connectDaemon(opts.log);
    const { mounts } = await vmStatus();
    for (const dir of [worktree, emuWorktree ?? worktree]) {
      if (!mounts.some((m) => dir === m || dir.startsWith(m + "/"))) {
        rpc.close();
        throw new Error(`${dir} is not under a VM mount (${mounts.join(", ")}); recreate the VM`);
      }
    }
    return new Harness(rpc, worktree, emuWorktree);
  }

  async build({ clean = false } = {}): Promise<BuildResult> {
    const r = await this.rpc.call<BuildResult>("build", {
      worktree: this.worktree,
      emuWorktree: this.emuWorktree,
      clean,
    });
    this.built = true;
    return r;
  }

  async session(opts: SessionOptions = {}): Promise<Session> {
    const scenes: Record<string, string> = {};
    if (opts.scene !== undefined) scenes["0"] = opts.scene;
    for (const [slot, text] of Object.entries(opts.scenes ?? {})) scenes[slot] = text;
    const build = opts.build ?? !this.built;
    const params: SessionCreateParams = {
      worktree: this.worktree,
      emuWorktree: this.emuWorktree,
      scenes,
      sceneSelect: opts.sceneSelect,
      nvram: opts.nvram ? resolve(opts.nvram) : undefined,
      build,
      boot: opts.boot,
      profile: opts.profile,
    };
    const info = await this.rpc.call<SessionInfo>("session.create", params);
    if (build) this.built = true;
    return new Session(this.rpc, info);
  }

  async sessions(): Promise<SessionInfo[]> {
    return this.rpc.call<SessionInfo[]>("session.list");
  }

  // Attaches to an existing session (e.g. one started from the CLI).
  async attach(id: string): Promise<Session> {
    const info = (await this.sessions()).find((s) => s.id === id);
    if (!info) throw new Error(`no such session: ${id}`);
    return new Session(this.rpc, info);
  }

  close(): void {
    this.rpc.close();
  }
}
