import { existsSync } from "node:fs";
import { join, resolve } from "node:path";
import { AnsibleSession, type AnsibleOptions } from "./ansible.ts";
import { BACKENDS, DEFAULT_BACKEND, type Backend, type BuildResult, type ModuleName, type SessionCreateParams, type SessionInfo } from "./protocol.ts";
import type { RpcClient } from "./rpc.ts";
import { Session } from "./session.ts";
import { TeletypeSession, teletypeSetup, type TeletypeOptions } from "./teletype.ts";
import { AVR32_DIR, connectDaemon, EMU_DIR, gitRoot, vmStatus, vmUp, type Logger } from "./vm.ts";

// Which module's firmware a worktree contains.
export function detectModule(worktree: string): ModuleName {
  if (existsSync(join(worktree, "src", "teletype.c")) && existsSync(join(worktree, "module", "main.c")))
    return "teletype";
  if (existsSync(join(worktree, "src", "ansible_grid.c"))) return "ansible";
  throw new Error(`${worktree} doesn't look like teletype or ansible firmware; pass module explicitly`);
}

// the backend named by AVR32_HARNESS_BACKEND, else native
export function defaultBackend(): Backend {
  const b = process.env.AVR32_HARNESS_BACKEND;
  if (!b) return DEFAULT_BACKEND;
  if (!(BACKENDS as string[]).includes(b)) throw new Error(`AVR32_HARNESS_BACKEND=${b}; expected ${BACKENDS.join(" or ")}`);
  return b as Backend;
}

export interface ConnectOptions {
  // default firmware worktree (defaults to the git root of the cwd)
  worktree?: string;
  // default emulator backend for sessions and builds (default:
  // AVR32_HARNESS_BACKEND, else native). avr32 runs the firmware's own AVR32
  // build (module/teletype.elf, src/ansible.elf); build it first.
  backend?: Backend;
  // more worktrees that sessions will use, so they're mounted up front
  // (mounting later restarts the VM)
  worktrees?: string[];
  log?: Logger;
}

export interface SessionOptions {
  // firmware worktree (default: the harness's)
  worktree?: string;
  // default: detected from the worktree
  module?: ModuleName;
  // emulator backend (default: the harness's)
  backend?: Backend;
  // path of a raw NVRAM image (must be inside a mounted repo)
  nvram?: string;
  // rebuild the emulator before starting (default: only for the first session
  // of each worktree)
  build?: boolean;
  // set false to create the session without booting; send "boot" yourself
  boot?: boolean;
  // raw emulator commands to run before boot
  setup?: string[];
  // run under callgrind (much slower); end with session.finishProfile()
  profile?: boolean;
  // link into the rack of this session: shared i2c bus and clock. Linking
  // happens after boot, with clocks aligned to the later of the two.
  link?: Session | string;
}

const sessionClass = (module: ModuleName) => (module === "teletype" ? TeletypeSession : AnsibleSession);

export class Harness {
  readonly worktree: string;
  readonly backend: Backend;
  readonly rpc: RpcClient;
  private log?: Logger;
  private built = new Set<string>();
  private mounted = new Set<string>();

  private constructor(rpc: RpcClient, worktree: string, backend: Backend, log?: Logger) {
    this.rpc = rpc;
    this.worktree = worktree;
    this.backend = backend;
    this.log = log;
  }

  // Starts the VM and daemon if needed and connects.
  static async connect(opts: ConnectOptions = {}): Promise<Harness> {
    const worktree = await gitRoot(resolve(opts.worktree ?? process.cwd()));
    const others = await Promise.all((opts.worktrees ?? []).map((w) => gitRoot(resolve(w))));
    const rpc = await connectDaemon(opts.log, [worktree, ...others]);
    const h = new Harness(rpc, worktree, opts.backend ?? defaultBackend(), opts.log);
    for (const w of [worktree, ...others]) h.mounted.add(w);
    return h;
  }

  private async resolveWorktree(path?: string): Promise<string> {
    const worktree = path ? await gitRoot(resolve(path)) : this.worktree;
    if (!this.mounted.has(worktree)) {
      const { mounts } = await vmStatus();
      if (!mounts.some((m) => worktree === m || worktree.startsWith(m + "/"))) {
        // restarts the VM, which ends existing sessions
        await vmUp(this.log, [worktree]);
      }
      this.mounted.add(worktree);
    }
    return worktree;
  }

  async build({
    worktree,
    module,
    backend,
    clean = false,
  }: { worktree?: string; module?: ModuleName; backend?: Backend; clean?: boolean } = {}): Promise<BuildResult> {
    const w = await this.resolveWorktree(worktree);
    const m = module ?? detectModule(w);
    const b = backend ?? this.backend;
    const r = await this.rpc.call<BuildResult>("build", {
      worktree: w,
      module: m,
      backend: b,
      emuDir: EMU_DIR,
      avr32Dir: AVR32_DIR,
      clean,
    });
    this.built.add(`${w}\0${m}\0${b}`);
    return r;
  }

  private async create(opts: SessionOptions, setup: string[], preset?: string): Promise<Session> {
    const worktree = await this.resolveWorktree(opts.worktree);
    const module = opts.module ?? detectModule(worktree);
    const backend = opts.backend ?? this.backend;
    const key = `${worktree}\0${module}\0${backend}`;
    const build = opts.build ?? !this.built.has(key);
    const params: SessionCreateParams = {
      worktree,
      module,
      backend,
      emuDir: EMU_DIR,
      avr32Dir: AVR32_DIR,
      setup: [...setup, ...(opts.setup ?? [])],
      nvram: opts.nvram ? resolve(opts.nvram) : undefined,
      preset,
      build,
      boot: opts.boot,
      profile: opts.profile,
      link: typeof opts.link === "string" ? opts.link : opts.link?.id,
    };
    const info = await this.rpc.call<SessionInfo>("session.create", params);
    if (build && !opts.profile) this.built.add(key);
    return new (sessionClass(module))(this.rpc, info);
  }

  // A session for whichever module the worktree contains.
  async session(opts: SessionOptions & TeletypeOptions & AnsibleOptions = {}): Promise<Session> {
    const worktree = await this.resolveWorktree(opts.worktree);
    const module = opts.module ?? detectModule(worktree);
    if (module === "teletype") return this.teletype({ ...opts, worktree });
    return this.ansible({ ...opts, worktree });
  }

  async teletype(opts: SessionOptions & TeletypeOptions = {}): Promise<TeletypeSession> {
    return (await this.create({ ...opts, module: "teletype" }, teletypeSetup(opts))) as TeletypeSession;
  }

  async ansible(opts: SessionOptions & AnsibleOptions = {}): Promise<AnsibleSession> {
    // the firmware's preset reader fails on compact JSON (it parses with small
    // fixed buffers), but handles indented JSON like the files it writes
    const preset = typeof opts.preset === "object" ? JSON.stringify(opts.preset, null, 2) : opts.preset;
    return (await this.create({ ...opts, module: "ansible" }, [], preset)) as AnsibleSession;
  }

  async sessions(): Promise<SessionInfo[]> {
    return this.rpc.call<SessionInfo[]>("session.list");
  }

  // Attaches to an existing session (e.g. one started from the CLI).
  async attach(id: string): Promise<Session> {
    const info = (await this.sessions()).find((s) => s.id === id);
    if (!info) throw new Error(`no such session: ${id}`);
    return new (sessionClass(info.module))(this.rpc, info);
  }

  close(): void {
    this.rpc.close();
  }
}
