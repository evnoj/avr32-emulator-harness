export { Harness, detectModule, defaultBackend, type ConnectOptions, type SessionOptions } from "./harness.ts";
export {
  Session,
  Grid,
  GridLeds,
  Arc,
  EmulatorError,
  dacToVolts,
  type State,
  type LogEntry,
  type WaitOptions,
} from "./session.ts";
export {
  TeletypeSession,
  DEFAULT_KEY_HOLD_MS,
  SCREEN_REFRESH_MS,
  type TeletypeState,
  type TeletypeMode,
  type TeletypeVars,
  type TeletypeOptions,
  teletypeScene,
} from "./teletype.ts";
export {
  AnsibleSession,
  KEY_SCAN_MS,
  FRONT_LONG_MS,
  type AnsibleState,
  type AnsibleMode,
  type AnsibleOptions,
} from "./ansible.ts";
export { Screen, SCREEN_WIDTH, SCREEN_HEIGHT, encodePng } from "./screen.ts";
export { chordReports, textReports, charReports, report, MOD, KEY, KEY_NAMES, type Report } from "./keys.ts";
export { vmStatus, vmUp, vmDown, vmDestroy, type VmStatus } from "./vm.ts";
export { BACKENDS, DEFAULT_BACKEND, FIRMWARE_ELF } from "./protocol.ts";
export type {
  Backend,
  BuildResult,
  SessionInfo,
  EmuResponse,
  ModuleName,
  ProfileReport,
  ProfileFunction,
} from "./protocol.ts";
export { runPerf, formatPerf, type PerfScenario, type PerfResult } from "./perf.ts";
export { useHarness, type UseHarnessOptions } from "./testing.ts";
