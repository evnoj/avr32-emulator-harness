// Framebuffer helpers: ASCII art and PNG encoding of the 128x64 4-bit screen.

import { deflateSync } from "node:zlib";

export const SCREEN_WIDTH = 128;
export const SCREEN_HEIGHT = 64;

export class Screen {
  readonly width: number;
  readonly height: number;
  // one brightness level (0-15) per pixel, row-major
  readonly pixels: Uint8Array;
  readonly lines: string[];

  constructor(width: number, height: number, pixels: Uint8Array, lines: string[]) {
    this.width = width;
    this.height = height;
    this.pixels = pixels;
    this.lines = lines;
  }

  static fromHex(width: number, height: number, hex: string, lines: string[]): Screen {
    const pixels = new Uint8Array(width * height);
    for (let i = 0; i < pixels.length; i++) pixels[i] = parseInt(hex[i], 16);
    return new Screen(width, height, pixels, lines);
  }

  pixel(x: number, y: number): number {
    return this.pixels[y * this.width + x];
  }

  get text(): string {
    return this.lines.join("\n");
  }

  // ' ' = off, '.' = dim (1-7), '#' = bright (8-15)
  ascii(): string {
    const rows: string[] = [];
    for (let y = 0; y < this.height; y++) {
      let row = "";
      for (let x = 0; x < this.width; x++) {
        const v = this.pixel(x, y);
        row += v === 0 ? " " : v < 8 ? "." : "#";
      }
      rows.push(row.trimEnd());
    }
    return rows.join("\n");
  }

  // grayscale PNG; each screen pixel becomes a scale x scale block
  png(scale = 4): Buffer {
    const w = this.width * scale;
    const h = this.height * scale;
    const raw = Buffer.alloc((w + 1) * h);
    for (let y = 0; y < h; y++) {
      const row = y * (w + 1);
      raw[row] = 0;
      for (let x = 0; x < w; x++) raw[row + 1 + x] = this.pixel(Math.floor(x / scale), Math.floor(y / scale)) * 17;
    }
    const ihdr = Buffer.alloc(13);
    ihdr.writeUInt32BE(w, 0);
    ihdr.writeUInt32BE(h, 4);
    ihdr[8] = 8; // bit depth
    ihdr[9] = 0; // grayscale
    return Buffer.concat([
      Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
      chunk("IHDR", ihdr),
      chunk("IDAT", deflateSync(raw)),
      chunk("IEND", Buffer.alloc(0)),
    ]);
  }
}

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(buf: Buffer): number {
  let c = 0xffffffff;
  for (const b of buf) c = CRC_TABLE[(c ^ b) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

function chunk(type: string, data: Buffer): Buffer {
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length);
  const td = Buffer.concat([Buffer.from(type, "ascii"), data]);
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(crc32(td));
  return Buffer.concat([len, td, crc]);
}
