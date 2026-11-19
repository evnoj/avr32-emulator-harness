// Drives one emulator process over its stdio line protocol, plus the i2c bus
// channel on fd 3 (see emu/core/bus.c).

import { spawn, type ChildProcess } from "node:child_process";
import { createInterface } from "node:readline";
import type { Duplex, Readable, Writable } from "node:stream";
import type { EmuResponse } from "./protocol.ts";

// answers a bus request from the emulator ("tick", "tx ...", "rx ...")
export type BusHandler = (request: string) => Promise<string>;

export class EmuProcess {
  readonly child: ChildProcess;
  private stdin: Writable;
  private pending: { resolve: (r: EmuResponse) => void; reject: (e: Error) => void }[] = [];
  private exitError: Error | undefined;
  private stderr = "";
  readonly exited: Promise<number>;

  private bus: Duplex;
  busHandler: BusHandler | undefined;
  onFollowerAddr: ((addr: number) => void) | undefined;
  // set while the emulator waits for the answer to its bus request; it then
  // serves "write"/"read" requests on the bus instead of reading stdin
  busWaiting = false;
  private busAnswer: ((line: string) => void) | undefined;

  constructor(command: string, args: string[] = []) {
    this.child = spawn(command, args, { stdio: ["pipe", "pipe", "pipe", "pipe"] });
    this.stdin = this.child.stdin!;
    this.bus = this.child.stdio[3] as Duplex;
    this.exited = new Promise((resolve) => this.child.on("exit", (code) => resolve(code ?? -1)));

    const lines = createInterface({ input: this.child.stdout as Readable });
    lines.on("error", () => {});
    lines.on("line", (line) => {
      const p = this.pending.shift();
      if (!p) return;
      try {
        p.resolve(JSON.parse(line) as EmuResponse);
      } catch {
        p.reject(new Error(`bad emulator output: ${line.slice(0, 200)}`));
      }
    });
    this.child.stderr!.on("data", (d: Buffer) => {
      this.stderr = (this.stderr + d.toString()).slice(-4000);
    });

    const busLines = createInterface({ input: this.bus });
    busLines.on("error", () => {});
    busLines.on("line", (line) => this.onBusLine(line));
    this.bus.on("error", () => {});

    // "close" (not "exit") so replies still buffered in stdout are delivered first
    this.child.on("close", (code, signal) => {
      this.exitError = new Error(
        `emulator exited (code ${code}, signal ${signal})${this.stderr ? `: ${this.stderr}` : ""}`,
      );
      for (const p of this.pending.splice(0)) p.reject(this.exitError);
    });
    this.stdin.on("error", () => {});
  }

  private onBusLine(line: string) {
    if (line.startsWith("addr ")) {
      this.onFollowerAddr?.(Number(line.slice(5)));
      return;
    }
    if (this.busAnswer) {
      const answer = this.busAnswer;
      this.busAnswer = undefined;
      answer(line);
      return;
    }
    // a request from the emulator
    this.busWaiting = true;
    const handler = this.busHandler ?? (async (r: string) => (r === "tick" ? "ok" : "handled 0"));
    handler(line)
      .catch(() => "handled 0")
      .then((answer) => {
        this.busWaiting = false;
        this.bus.write(answer + "\n");
      });
  }

  // Sends a request to the emulator over the bus; only valid while it waits
  // for an answer to its own request (busWaiting).
  busRequest(request: string): Promise<string> {
    return new Promise((resolve) => {
      this.busAnswer = resolve;
      this.bus.write(request + "\n");
    });
  }

  get pid(): number {
    return this.child.pid ?? -1;
  }

  get alive(): boolean {
    return this.exitError === undefined;
  }

  exec(commands: string[]): Promise<EmuResponse[]> {
    if (this.exitError) return Promise.reject(this.exitError);
    for (const c of commands) {
      if (/[\r\n]/.test(c)) return Promise.reject(new Error("emulator commands must be single lines"));
    }
    const replies = commands.map(
      () =>
        new Promise<EmuResponse>((resolve, reject) => {
          this.pending.push({ resolve, reject });
        }),
    );
    this.stdin.write(commands.map((c) => c + "\n").join(""));
    return Promise.all(replies);
  }

  kill(): void {
    this.child.kill("SIGKILL");
  }
}
