import { connect, type Socket } from "node:net";
import { createInterface } from "node:readline";
import type { RpcResponse } from "./protocol.ts";

export class RpcCallError extends Error {
  output?: string;
  constructor(message: string, output?: string) {
    super(output ? `${message}\n${output}` : message);
    this.output = output;
  }
}

export class RpcClient {
  private sock: Socket;
  private nextId = 1;
  private pending = new Map<number, { resolve: (v: unknown) => void; reject: (e: Error) => void }>();
  private closed: Error | undefined;

  private constructor(sock: Socket) {
    this.sock = sock;
    const lines = createInterface({ input: sock });
    // readline re-emits socket errors; they are handled via the socket below
    lines.on("error", () => {});
    lines.on("line", (line) => {
      let res: RpcResponse;
      try {
        res = JSON.parse(line);
      } catch {
        return;
      }
      const p = this.pending.get(res.id);
      if (!p) return;
      this.pending.delete(res.id);
      if (res.error) p.reject(new RpcCallError(res.error.message, res.error.output));
      else p.resolve(res.result);
    });
    const fail = (e: Error) => {
      this.closed = e;
      for (const p of this.pending.values()) p.reject(e);
      this.pending.clear();
    };
    sock.on("error", fail);
    sock.on("close", () => fail(new Error("connection to the harness daemon closed")));
  }

  static connect(port: number, host = "127.0.0.1", timeoutMs = 2000): Promise<RpcClient> {
    return new Promise((resolve, reject) => {
      const sock = connect(port, host);
      const timer = setTimeout(() => {
        sock.destroy();
        reject(new Error(`timed out connecting to ${host}:${port}`));
      }, timeoutMs);
      sock.once("connect", () => {
        clearTimeout(timer);
        resolve(new RpcClient(sock));
      });
      sock.once("error", (e) => {
        clearTimeout(timer);
        reject(e);
      });
    });
  }

  call<T>(method: string, params?: unknown): Promise<T> {
    if (this.closed) return Promise.reject(this.closed);
    const id = this.nextId++;
    return new Promise<T>((resolve, reject) => {
      this.pending.set(id, { resolve: resolve as (v: unknown) => void, reject });
      this.sock.write(JSON.stringify({ id, method, params }) + "\n");
    });
  }

  close(): void {
    this.sock.end();
  }
}
