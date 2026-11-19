// Drives one tt-emu process over its stdio line protocol.

import { spawn, type ChildProcessWithoutNullStreams } from "node:child_process";
import { createInterface } from "node:readline";
import type { EmuResponse } from "./protocol.ts";

export class EmuProcess {
  readonly child: ChildProcessWithoutNullStreams;
  private pending: { resolve: (r: EmuResponse) => void; reject: (e: Error) => void }[] = [];
  private exitError: Error | undefined;
  private stderr = "";
  readonly exited: Promise<number>;

  constructor(command: string, args: string[] = [], cwd?: string) {
    this.child = spawn(command, args, { cwd, stdio: ["pipe", "pipe", "pipe"] });
    this.exited = new Promise((resolve) => this.child.on("exit", (code) => resolve(code ?? -1)));
    const lines = createInterface({ input: this.child.stdout });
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
    this.child.stderr.on("data", (d: Buffer) => {
      this.stderr = (this.stderr + d.toString()).slice(-4000);
    });
    // "close" (not "exit") so replies still buffered in stdout are delivered first
    this.child.on("close", (code, signal) => {
      this.exitError = new Error(
        `emulator exited (code ${code}, signal ${signal})${this.stderr ? `: ${this.stderr}` : ""}`,
      );
      for (const p of this.pending.splice(0)) p.reject(this.exitError);
    });
    this.child.stdin.on("error", () => {});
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
    this.child.stdin.write(commands.map((c) => c + "\n").join(""));
    return Promise.all(replies);
  }

  kill(): void {
    this.child.kill("SIGKILL");
  }
}
