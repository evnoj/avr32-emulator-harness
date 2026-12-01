// JSON-RPC protocol between the client library (host) and ttd (VM).
// Newline-delimited JSON over a unix socket.

export const PROTOCOL_VERSION = 3;

export const VM_NAME = process.env.AVR32_HARNESS_VM ?? "avr32-harness";
export const GUEST_SOCKET = "/tmp/avr32-harness/ttd.sock";
export const GUEST_LOG = "/tmp/avr32-harness/ttd.log";

export type ModuleName = "teletype" | "ansible";
export const MODULES: ModuleName[] = ["teletype", "ansible"];

// native: the firmware compiled for Linux against mock hardware (emu/).
// avr32: the firmware's own AVR32 ELF run by the instruction-level emulator
// (avr32emu/); needs the ELF built in the worktree first.
export type Backend = "native" | "avr32";
export const BACKENDS: Backend[] = ["native", "avr32"];
export const DEFAULT_BACKEND: Backend = "native";

// where each module's build puts its ELF, relative to the worktree
export const FIRMWARE_ELF: Record<ModuleName, string> = {
  teletype: "module/teletype.elf",
  ansible: "src/ansible.elf",
};

// how to build each module's firmware in the toolchain container: the command
// from the worktree root, and the version file its makefile generates
export const FIRMWARE_BUILD: Record<ModuleName, { make: string; gitVersion: string }> = {
  teletype: { make: "make", gitVersion: "module/gitversion.c" },
  ansible: { make: "cd src; make", gitVersion: "src/gitversion.c" },
};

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
  module: ModuleName;
  // the harness emu/ directory to build with (the client's own)
  emuDir: string;
  // the harness avr32emu/ directory (for the avr32 backend)
  avr32Dir?: string;
  backend?: Backend;
  clean?: boolean;
  // profile builds use a fixed version string so screens match across checkouts
  profile?: boolean;
}

export interface BuildResult {
  binary: string;
  buildDir: string;
  output: string;
}

export interface SessionCreateParams extends BuildParams {
  // build before starting (default true)
  build?: boolean;
  // raw emulator commands to run before boot (e.g. teletype scene_load)
  setup?: string[];
  // path (inside the VM) of a raw NVRAM image to boot from
  nvram?: string;
  // ansible: preset JSON loaded into flash before boot
  preset?: string;
  boot?: boolean;
  // run the emulator under callgrind; collect the report with session.profile
  profile?: boolean;
  // join the rack of this session: a shared i2c bus and clock
  link?: string;
}

export interface SessionInfo {
  id: string;
  module: ModuleName;
  backend: Backend;
  worktree: string;
  binary: string;
  pid: number;
  rack?: string;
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
  // everything until main() first waits for an event
  boot: number;
  // timer interrupt work after boot (CV slew/DAC, timer callbacks)
  interrupts: number;
  // main loop work after boot (event handlers: scripts, keys, screen, grid...)
  events: number;
  total: number;
  // after boot
  functions: ProfileFunction[];
}
