import assert from "node:assert/strict";
import { describe, test } from "node:test";
import { teletypeScene as scene } from "../../src/teletype.ts";
import { useHarness } from "../../src/testing.ts";

// run against a teletype firmware worktree
const worktree = process.env.TELETYPE_WORKTREE;

describe("teletype", { skip: !worktree && "set TELETYPE_WORKTREE" }, () => {
const { teletype: session } = useHarness({ worktree });

test("front button opens scene read mode; a held second press loads the scene chosen by PARAM", async () => {
  const tt = await session({
    scenes: { 0: scene({ I: ["X 100"] }), 7: scene({ I: ["X 107"] }, "SEVEN") },
  });
  // 16 slots, two knob positions per slot with a dead zone between them
  await tt.setParam((7 * 2 + 0.5) / 32);
  await tt.pressFront();
  await tt.advance(100);
  assert.equal(await tt.mode(), "preset_read");
  await tt.waitForText("SEVEN", { timeoutMs: 500 });
  // the load happens after ~15 key timer ticks (71ms) of holding
  await tt.front(true);
  await tt.advance(1200);
  await tt.front(false);
  await tt.advance(100);
  const v = await tt.vars();
  assert.equal(v.scene, 7);
  assert.equal(v.x, 107);
  assert.equal(await tt.mode(), "live");
});

test("i2c leader messages are logged", async () => {
  const tt = await session();
  const mark = (await tt.state()).logSeq;
  await tt.command("JF.TR 1 1");
  const tx = await tt.log(mark, ["ii_tx"]);
  assert.equal(tx.length, 1);
  assert.ok(tx[0].type === "ii_tx" && tx[0].addr === 0x70, `sent to ${JSON.stringify(tx[0])}`);
});

test("i2c follower responses are returned to scripts", async () => {
  const tt = await session();
  // TI.IN 1 sends port 4 to the TELEXi at 0x68, then reads 2 bytes
  await tt.iiResponse(0x68, 4, [0x12, 0x34]);
  await tt.command("X TI.IN 1");
  const v = await tt.vars();
  const rx = await tt.log(0, ["ii_rx"]);
  assert.equal(rx.length, 1);
  assert.equal(v.x, 0x1234);
});
});
