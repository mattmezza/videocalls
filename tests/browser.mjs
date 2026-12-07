import assert from "node:assert/strict";
import { mkdir } from "node:fs/promises";
import { networkInterfaces } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { chromium, firefox, webkit } from "playwright";
import { closePage, connect, createExternalRoom, decoded, endExternalRoom, fixture, waitNoPeers } from "./fixtures.mjs";

const browserName = process.env.VC_BROWSER || "chromium";
const engine = { chromium, firefox, webkit }[browserName];
assert(engine, "VC_BROWSER selects chromium, firefox or webkit");
const chromiumArgs = ["--autoplay-policy=no-user-gesture-required", "--ignore-certificate-errors",
  "--disable-background-timer-throttling", "--disable-renderer-backgrounding"];
const browser = await engine.launch(browserName === "chromium" ? { args: chromiumArgs } :
  browserName === "firefox" ? { firefoxUserPrefs: { "media.autoplay.default": 0, "media.peerconnection.ice.loopback": true } } : {});
const mediaIp = browserName === "firefox" ? Object.values(networkInterfaces()).flat()
  .find(address => address.family === "IPv4" && !address.internal)?.address : undefined;
const target = process.env.VC_BASE_URL;
const variants = process.env.VC_MODE ? [process.env.VC_MODE] : browserName === "chromium" ? ["direct", "udp", "tls"] : ["direct"];
try {
  for (const mode of variants) {
    const server = target ? { baseUrl: target, logs: () => "" } : await fixture(process.argv[2] || "build/videocalls",
      { relay: mode === "direct" ? null : mode, mediaIp: mode === "direct" ? mediaIp : undefined });
    const room = target ? `browser-${Date.now()}` : "test";
    if (target) await createExternalRoom(server.baseUrl, room, 4);
    const a = await browser.newPage(), b = await browser.newPage();
    const pages = [a, b];
    if (process.env.VC_DEBUG) for (const page of pages) {
      page.on("console", event => console.error("browser:", event.text()));
      page.on("websocket", ws => {
        ws.on("framesent", frame => {
          const body = JSON.parse(frame.payload.toString());
          if (body.type === "offer") console.error(body.sdp);
          else if (body.type === "candidate") console.error("sent", body.type, body.candidate?.candidate);
          else console.error("sent", body.type);
        });
        ws.on("framereceived", frame => {
          const body = JSON.parse(frame.payload.toString());
          console.error("received", body.type, body.candidate || body.code || "");
        });
      });
    }
    try {
      const reports = await Promise.all([
        connect(a, server.baseUrl, "alex", { room, external: Boolean(target), relay: mode !== "direct" && !process.env.VC_ALLOW_DIRECT }),
        connect(b, server.baseUrl, "blair", { room, external: Boolean(target), relay: mode !== "direct" && !process.env.VC_ALLOW_DIRECT })
      ]);
      assert(reports.every(report => report.state === "connected"));
      await a.evaluate(() => window.room.setVisibleTiles([{ participantId: "blair", height: 270 }]));
      await b.evaluate(() => window.room.setVisibleTiles([{ participantId: "alex", height: 540, pinned: true }]));
      await Promise.all(pages.map(page => decoded(page)));
      const selection = await Promise.all(pages.map(page => page.evaluate(() => window.room.diagnostics())));
      if (mode !== "direct") {
        for (const report of selection) {
          assert.equal(report.candidatePair.local, "relay");
          assert.equal(report.candidatePair.protocol, mode === "tls" ? "tls" : "udp");
        }
      } else {
        await a.evaluate(() => window.room.startScreenShare());
        await decoded(b, { screen: true });
        await b.waitForFunction(() => window.room.status === "connected");
        assert.equal(await b.evaluate(async () => {
          try { await window.room.startScreenShare(); return "accepted"; } catch (error) { return error.code; }
        }), "presenter_already_sharing");
        await a.evaluate(() => window.room.stopScreenShare());
        await b.waitForFunction(() => ![...window.room.subscriptions.values()].some(item => item.kind === "screen"));
        await b.evaluate(() => window.room.setVisibleTiles([], { hidden: true }));
        await b.waitForFunction(() => ![...window.room.subscriptions.values()].some(item => item.kind === "camera"));
        if (browserName === "chromium") {
          await sleep(500);
          await b.evaluate(() => window.room.setVisibleTiles([{ participantId: "alex", height: 180 }]));
          await b.waitForFunction(() => [...window.room.subscriptions.values()].some(item => item.kind === "camera"));
          const headers = target ? { Authorization: `Bearer ${process.env.VC_API_KEY}` } : {};
          const response = await fetch(new URL("/metrics", server.baseUrl), { headers });
          assert(response.ok);
          assert.match(await response.text(), /^videocalls_keyframe_requests_total [1-9]\d*$/m);
        }
        await a.evaluate(() => window.room.setMicrophone(false));
        await b.waitForFunction(() => !window.room.participants.get("alex").audio);
        await a.evaluate(() => window.room.ws.close());
        await a.waitForFunction(() => window.room.status === "connected" && window.room.reconnects === 1);
        await a.evaluate(() => window.room.setMicrophone(true));
        await b.waitForFunction(() => window.room.participants.size === 1 && window.room.participants.get("alex").audio);
        await a.evaluate(() => window.room.setVisibleTiles([{ participantId: "blair", height: 270 }]));
        await decoded(a);
        await a.evaluate(async () => {
          const calls = await import("/sdk/v1/videocalls.mjs");
          const form = document.querySelector("#join");
          if (form) form.hidden = true;
          window.dispose = calls.mount(document.querySelector("#call"), { room: window.room });
        });
        if (process.env.VC_SCREENSHOTS) {
          await mkdir("build/screenshots", { recursive: true });
          await a.screenshot({ path: `build/screenshots/${browserName}-call.png` });
          await a.setViewportSize({ width: 400, height: 820 });
          await a.screenshot({ path: `build/screenshots/${browserName}-mobile-layout.png` });
        }
      }
      console.log(JSON.stringify({ browser: browserName, version: browser.version(), mode, reports: selection }));
    } catch (error) {
      console.error(server.logs());
      throw error;
    } finally {
      await Promise.all(pages.map(closePage));
      if (target) await endExternalRoom(server.baseUrl, room);
      else await waitNoPeers(server.baseUrl).finally(server.close);
    }
  }
} finally {
  await browser.close();
}
