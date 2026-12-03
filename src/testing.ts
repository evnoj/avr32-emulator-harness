// Helpers for node:test end-to-end tests.

import { after, before } from "node:test";
import type { AnsibleInstance, AnsibleOptions } from "./ansible.ts";
import { Harness, type ConnectOptions, type InstanceOptions, type RackMember } from "./harness.ts";
import type { Instance, Rack } from "./instance.ts";
import type { TeletypeInstance, TeletypeOptions } from "./teletype.ts";

// Connects once per test file (or describe block) and closes the instances it
// started afterwards. The artifact directory and backend come from the
// options, else from AVR32_HARNESS_ARTIFACTS and AVR32_HARNESS_BACKEND, else
// build/harness and native.
export function useHarness(opts: ConnectOptions = {}) {
  let h: Harness | undefined;
  const started: (Instance | Rack)[] = [];
  before(async () => {
    h = await Harness.connect(opts);
  });
  after(async () => {
    await Promise.all(started.map((s) => s.close()));
    h?.close();
  });
  const track = <T extends Instance | Rack>(s: T): T => {
    started.push(s);
    return s;
  };
  return {
    harness: () => h!,
    teletype: async (o?: InstanceOptions & TeletypeOptions): Promise<TeletypeInstance> => track(await h!.teletype(o)),
    ansible: async (o?: InstanceOptions & AnsibleOptions): Promise<AnsibleInstance> => track(await h!.ansible(o)),
    // several modules powered on together, sharing an i2c bus and a clock
    rack: async (members: RackMember[], o?: { name?: string }): Promise<Rack> => track(await h!.rack(members, o)),
  };
}
