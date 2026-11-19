import assert from "node:assert/strict";
import { describe, test } from "node:test";
import { teletypeScene as scene } from "../../src/teletype.ts";
import { useHarness } from "../../src/testing.ts";

// run against a teletype firmware worktree
const worktree = process.env.TELETYPE_WORKTREE;

describe("teletype", { skip: !worktree && "set TELETYPE_WORKTREE" }, () => {
const { teletype: session } = useHarness({ worktree });

test("tab cycles live, edit and pattern modes", async () => {
  const tt = await session();
  assert.equal(await tt.mode(), "live");
  await tt.key("tab");
  assert.equal(await tt.mode(), "edit");
  await tt.key("tab");
  assert.equal(await tt.mode(), "pattern");
  await tt.key("tab");
  assert.equal(await tt.mode(), "live");
});

test("win-F1 opens script 1 in the editor (this fork swaps alt and win)", async () => {
  const tt = await session();
  await tt.key("win-f1");
  assert.equal(await tt.mode(), "edit");
  await tt.type("CV 1 V 2\n");
  await tt.advance(70);
  const lines = await tt.screenText();
  assert.equal(lines[0], "CV 1 V 2");
  assert.equal(lines[7], "1");
  assert.match(await tt.sceneDump(), /#1\nCV 1 V 2\n/);
});

test("ctrl-F1 toggles the mute for script 1", async () => {
  const tt = await session({ scene: scene({ "1": ["A ADD A 1"] }) });
  await tt.key("ctrl-f1");
  assert.equal((await tt.vars()).mutes[0], 1);
  await tt.trigger(1);
  assert.equal((await tt.vars()).a, 1, "muted script did not run");
  await tt.key("ctrl-f1");
  assert.equal((await tt.vars()).mutes[0], 0);
});

test("capslock acts as ctrl", async () => {
  const tt = await session();
  await tt.key("capslock-f1");
  assert.equal((await tt.vars()).mutes[0], 1);
});

test("capslock released clears the ctrl modifier", async () => {
  const tt = await session({ scene: scene({ "1": ["A ADD A 1"] }) });
  await tt.key("capslock-f2");
  await tt.key("f1");
  const v = await tt.vars();
  assert.equal(v.mutes[0], 0);
  assert.equal(v.a, 2);
});

test("shifted characters are typed", async () => {
  const tt = await session();
  await tt.command("X 3; Y 4");
  await tt.command("Z + X Y");
  assert.equal((await tt.vars()).z, 7);
});

test("backspace edits the input line", async () => {
  const tt = await session();
  await tt.type("X 12");
  await tt.key("backspace");
  await tt.type("3\n");
  assert.equal((await tt.vars()).x, 13);
});
});
