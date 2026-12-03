import { existsSync, readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { AnsibleInstance, type AnsibleOptions } from "./ansible.ts";
import { Instance, Rack } from "./instance.ts";
import {
  ARTIFACT_EXT,
  BACKENDS,
  DEFAULT_BACKEND,
  type Backend,
  type InstanceCreateParams,
  type InstanceInfo,
  type ModuleName,
  type RackInfo,
} from "./protocol.ts";
import type { RpcClient } from "./rpc.ts";
import { artifactsDir, connectDaemon, type Logger } from "./runtime.ts";
import { TeletypeInstance, teletypeSetup, type TeletypeOptions } from "./teletype.ts";

// the backend named by AVR32_HARNESS_BACKEND, else native
export function defaultBackend(): Backend {
  const b = process.env.AVR32_HARNESS_BACKEND;
  if (!b) return DEFAULT_BACKEND;
  if (!(BACKENDS as string[]).includes(b)) throw new Error(`AVR32_HARNESS_BACKEND=${b}; expected ${BACKENDS.join(" or ")}`);
  return b as Backend;
}

export interface ConnectOptions {
  // directory holding the built artifacts and the harness image id (default:
  // AVR32_HARNESS_ARTIFACTS, else build/harness). The harness never builds:
  // see README.md, "What the harness needs".
  artifacts?: string;
  // which artifact module instances run by default: MODULE.native (native) or
  // MODULE.elf (avr32). Default: AVR32_HARNESS_BACKEND, else native.
  backend?: Backend;
  log?: Logger;
}

export interface InstanceOptions {
  // the built firmware to run, relative to the artifact directory (default:
  // the module's artifact for the backend, e.g. teletype.native)
  artifact?: string;
  // picks the default artifact (default: the harness's backend)
  backend?: Backend;
  // a unique label to address the instance by, e.g. from the CLI
  name?: string;
  // join this rack (a name, a Rack, or another instance's rack): shared i2c
  // bus and clock. The newcomer boots first, then its clock is aligned with
  // the rack's. Default: a rack of its own. To power several modules on
  // together, use Harness.rack.
  rack?: string | Rack | Instance;
  // NVRAM image to boot from: a file on the host, or its bytes
  nvram?: string | Uint8Array;
  // set false to create the instance without booting; send "boot" yourself
  boot?: boolean;
  // raw emulator commands to run before boot
  setup?: string[];
  // native backend: run under callgrind (much slower); end with finishProfile()
  profile?: boolean;
}

// one module of a rack started together
export type RackMember =
  | ({ module: "teletype" } & InstanceOptions & TeletypeOptions)
  | ({ module: "ansible" } & InstanceOptions & AnsibleOptions);

const instanceClass = (module: ModuleName) => (module === "teletype" ? TeletypeInstance : AnsibleInstance);

export class Harness {
  readonly artifacts: string;
  readonly backend: Backend;
  readonly rpc: RpcClient;

  private constructor(rpc: RpcClient, artifacts: string, backend: Backend) {
    this.rpc = rpc;
    this.artifacts = artifacts;
    this.backend = backend;
  }

  // Connects to the daemon for the artifact directory, starting its container
  // if needed.
  static async connect(opts: ConnectOptions = {}): Promise<Harness> {
    const artifacts = artifactsDir(opts.artifacts);
    const rpc = await connectDaemon(artifacts, opts.log);
    return new Harness(rpc, artifacts, opts.backend ?? defaultBackend());
  }

  // the conventional artifact for a module on a backend, e.g. teletype.elf
  artifactFor(module: ModuleName, backend: Backend = this.backend): string {
    return `${module}.${ARTIFACT_EXT[backend]}`;
  }

  // artifacts present in the directory (MODULE.native, MODULE.elf)
  listArtifacts(): string[] {
    return readdirSync(this.artifacts)
      .filter((f) => /\.(native|elf)$/.test(f))
      .sort();
  }

  private params(
    module: ModuleName | undefined,
    opts: InstanceOptions & TeletypeOptions & AnsibleOptions,
  ): InstanceCreateParams {
    const artifact = opts.artifact ?? (module ? this.artifactFor(module, opts.backend) : undefined);
    if (!artifact) throw new Error("pass an artifact (or use teletype() / ansible())");
    if (!existsSync(join(this.artifacts, artifact)))
      throw new Error(`${artifact} not found in ${this.artifacts}; build it first (found: ${this.listArtifacts().join(", ") || "nothing"})`);
    // the firmware's preset reader fails on compact JSON (it parses with small
    // fixed buffers), but handles indented JSON like the files it writes
    const preset = typeof opts.preset === "object" ? JSON.stringify(opts.preset, null, 2) : opts.preset;
    const nvram =
      opts.nvram === undefined
        ? undefined
        : Buffer.from(typeof opts.nvram === "string" ? readFileSync(opts.nvram) : opts.nvram).toString("base64");
    const rack = opts.rack === undefined ? undefined : typeof opts.rack === "string" ? opts.rack : opts.rack instanceof Rack ? opts.rack.id : opts.rack.rack;
    return {
      artifact,
      name: opts.name,
      rack,
      setup: [...teletypeSetup(opts), ...(opts.setup ?? [])],
      nvram,
      preset,
      boot: opts.boot,
      profile: opts.profile,
    };
  }

  private wrap(info: InstanceInfo, expected?: ModuleName): Instance {
    if (expected && info.module !== expected) {
      void this.rpc.call("instance.close", { id: info.id }).catch(() => {});
      throw new Error(`${info.artifact} is ${info.module} firmware, not ${expected}`);
    }
    return new (instanceClass(info.module))(this.rpc, info);
  }

  // An instance of whatever module the artifact holds.
  async instance(opts: InstanceOptions & TeletypeOptions & AnsibleOptions & { artifact: string }): Promise<Instance> {
    return this.wrap(await this.rpc.call<InstanceInfo>("instance.create", this.params(undefined, opts)));
  }

  async teletype(opts: InstanceOptions & TeletypeOptions = {}): Promise<TeletypeInstance> {
    const info = await this.rpc.call<InstanceInfo>("instance.create", this.params("teletype", opts));
    return this.wrap(info, "teletype") as TeletypeInstance;
  }

  async ansible(opts: InstanceOptions & AnsibleOptions = {}): Promise<AnsibleInstance> {
    const info = await this.rpc.call<InstanceInfo>("instance.create", this.params("ansible", opts));
    return this.wrap(info, "ansible") as AnsibleInstance;
  }

  // Starts several modules together as one rack, like powering on a case:
  // every module boots before the i2c bus connects them. rack.instances holds
  // them in the order given.
  async rack(members: RackMember[], { name }: { name?: string } = {}): Promise<Rack> {
    const res = await this.rpc.call<{ rack: RackInfo; instances: InstanceInfo[] }>("rack.create", {
      name,
      instances: members.map(({ module, ...opts }) => this.params(module, opts)),
    });
    const instances = res.instances.map((info, i) => this.wrap(info, members[i].module));
    return new Rack(this.rpc, res.rack, instances);
  }

  async instances(): Promise<InstanceInfo[]> {
    return this.rpc.call<InstanceInfo[]>("instance.list");
  }

  async racks(): Promise<RackInfo[]> {
    return this.rpc.call<RackInfo[]>("rack.list");
  }

  // Attaches to a running instance by id or name (e.g. one the CLI started).
  async attach(ref: string): Promise<Instance> {
    const info = (await this.instances()).find((i) => i.id === ref || i.name === ref);
    if (!info) throw new Error(`no such instance: ${ref}`);
    return this.wrap(info);
  }

  // Attaches to a running rack by id or name.
  async attachRack(ref: string): Promise<Rack> {
    const info = (await this.racks()).find((r) => r.id === ref || r.name === ref);
    if (!info) throw new Error(`no such rack: ${ref}`);
    const all = await this.instances();
    return new Rack(this.rpc, info, all.filter((i) => i.rack === info.id).map((i) => this.wrap(i)));
  }

  // Closes every instance in this artifact directory's daemon.
  async closeAll(): Promise<void> {
    await this.rpc.call("instance.closeAll");
  }

  close(): void {
    this.rpc.close();
  }
}
