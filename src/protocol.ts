// JSON-RPC protocol between the client library (host) and ttd (VM).
// Newline-delimited JSON over a unix socket.

export const PROTOCOL_VERSION = 1;

export const VM_NAME = process.env.TT_HARNESS_VM ?? "tt-harness";
export const GUEST_SOCKET = "/tmp/tt-harness/ttd.sock";
export const GUEST_LOG = "/tmp/tt-harness/ttd.log";

export interface RpcRequest {
  id: number;
  method: string;
  params?: unknown;
}

export interface RpcResponse {
  id: number;
  result?: unknown;
  error?: { message: string; output?: string };
}

export interface PingResult {
  protocol: number;
  pid: number;
  source: string;
}

export interface BuildParams {
  // firmware worktree
  worktree: string;
  // worktree whose harness/emu sources to use (default: worktree). Lets a
  // baseline checkout that predates the harness be built.
  emuWorktree?: string;
  clean?: boolean;
  // profile builds use a fixed version string so screens match across checkouts
  profile?: boolean;
}

export interface BuildResult {
  binary: string;
  buildDir: string;
  output: string;
}

export interface SessionCreateParams {
  worktree: string;
  emuWorktree?: string;
  // scene slot -> scene text (teletype scene file format), loaded into flash before boot
  scenes?: Record<string, string>;
  // flash slot to boot into (defaults to 0)
  sceneSelect?: number;
  // path (inside the VM) of a raw NVRAM image to boot from
  nvram?: string;
  // build before starting (default true)
  build?: boolean;
  boot?: boolean;
  // run the emulator under callgrind; collect the report with session.profile
  profile?: boolean;
}

export interface ProfileFunction {
  // file relative to the worktree
  file: string;
  name: string;
  // instructions executed in the function and its callees (inclusive) or itself (self)
  inclusive: number;
  self: number;
}

// Instruction counts (x86-64, deterministic) of firmware code, excluding the
// emulator's mock hardware. A relative measure; not AVR32 cycles.
export interface ProfileReport {
  // initialize_module
  boot: number;
  // timer interrupt work (process_timers: CV slew/DAC, timer callbacks)
  interrupts: number;
  // main loop event handlers (scripts, keys, screen refresh, ...)
  events: number;
  total: number;
  functions: ProfileFunction[];
}

export interface SessionInfo {
  id: string;
  worktree: string;
  binary: string;
  pid: number;
  createdAt: string;
  lastUsedAt: string;
}

export interface SessionExecParams {
  id: string;
  commands: string[];
}

// one raw emulator response per command
export type EmuResponse = { ok: boolean; error?: string } & Record<string, unknown>;

export interface SessionExecResult {
  results: EmuResponse[];
}
