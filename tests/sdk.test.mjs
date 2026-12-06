import assert from "node:assert/strict";
import test from "node:test";
import { createVideocalls, preflight } from "../sdk/videocalls.mjs";

test("preflight can run before mounting or in a server environment", () => {
  const result = preflight();
  assert.equal(result.webrtc, false);
  assert.equal(result.capture, false);
  assert.equal(result.cameraPolicy, null);
});

test("the SDK validates its entry points", async () => {
  assert.throws(() => createVideocalls(), /getJoinCredentials/);
  const calls = createVideocalls({ getJoinCredentials: async () => {} });
  await assert.rejects(calls.join({}), /callId/);
  await assert.rejects(calls.join({ callId: "test" }), { code: "webrtc_unavailable" });
});
