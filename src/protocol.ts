// JSON-RPC protocol between the client library (host) and the daemon, which
// runs in the harness container. Newline-delimited JSON over TCP.

// bump when the RPC below changes
export const PROTOCOL_VERSION = 4;
// the emulators' stdin/stdout command protocol (EMU_PROTOCOL in emu/core/emu.h
// and avr32emu/src/emu.h); the daemon refuses an emulator built against another
export const EMU_PROTOCOL = 1;

// inside the container
export const DAEMON_PORT = 7000;
export const ARTIFACTS_MOUNT = "/artifacts";
export const AVR32EMU = "/opt/harness/bin/avr32emu";

export type ModuleName = "teletype" | "ansible";
export const MODULES: ModuleName[] = ["teletype", "ansible"];

// native: the firmware compiled for Linux against mock hardware (a binary made
// by the image's build-native). avr32: the firmware's own AVR32 ELF, run by the
// instruction-level emulator. The daemon tells them apart by the artifact.
export type Backend = "native" | "avr32";
export const BACKENDS: Backend[] = ["native", "avr32"];
export const DEFAULT_BACKEND: Backend = "native";

// conventional artifact names in an artifact directory: MODULE.native, MODULE.elf
export const ARTIFACT_EXT: Record<Backend, string> = { native: "native", avr32: "elf" };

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

// the first request on a connection
export interface HelloParams {
  token: string;
  protocol: number;
}

export interface HelloResult {
  protocol: number;
  pid: number;
}

export interface InstanceCreateParams {
  // the built firmware to run: a path relative to the artifact directory
  artifact: string;
  // a unique label to address the instance by, besides its id
  name?: string;
  // rack to join, by name or id (created if there is none by that name). A
  // rack shares an i2c bus and a clock. Default: a new rack of its own.
  rack?: string;
  // raw emulator commands to run before boot (e.g. teletype scene_load)
  setup?: string[];
  // NVRAM image to boot from, base64
  nvram?: string;
  // ansible: preset JSON loaded into flash before boot
  preset?: string;
  boot?: boolean;
  // native only: run under callgrind; collect the report with instance.profile
  profile?: boolean;
}

export interface RackCreateParams {
  name?: string;
  // started together: all are booted before the bus connects them
  instances: InstanceCreateParams[];
}

export interface InstanceInfo {
  id: string;
  name?: string;
  module: ModuleName;
  backend: Backend;
  artifact: string;
  pid: number;
  rack: string;
  createdAt: string;
  lastUsedAt: string;
}

export interface RackInfo {
  id: string;
  name?: string;
  instances: string[];
}

export interface InstanceExecParams {
  id: string;
  commands: string[];
}

// one raw emulator response per command
export interface EmuResponse {
  ok: boolean;
  error?: string;
  [key: string]: unknown;
}

export interface ProfileFunction {
  // source file, relative to the firmware source root
  file: string;
  name: string;
  // instructions executed in the function and its callees (inclusive) or itself (self)
  inclusive: number;
  self: number;
}

export interface ProfileReport {
  // instructions executed by firmware code, split by when they ran
  boot: number;
  interrupts: number;
  events: number;
  total: number;
  functions: ProfileFunction[];
}
