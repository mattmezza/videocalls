import assert from "node:assert/strict";
import { mkdir } from "node:fs/promises";
import { networkInterfaces } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { chromium, firefox, webkit } from "playwright";
import { closePage, connect, createExternalRoom, decoded, endExternalRoom, fixture, waitNoPeers } from "./fixtures.mjs";

const browserName = process.env.VC_BROWSER || "chromium";
const engine = { chromium, firefox, webkit }[browserName];
assert(engine, "VC_BROWSER selects chromium, firefox or webkit");
const testGpuEffects = process.env.VC_BACKGROUND_GPU === "1";
const chromiumArgs = ["--autoplay-policy=no-user-gesture-required", "--ignore-certificate-errors",
  "--disable-background-timer-throttling", "--disable-renderer-backgrounding"];
if (testGpuEffects) chromiumArgs.push("--enable-gpu", "--use-gl=angle", "--use-angle=gl");
const browser = await engine.launch(browserName === "chromium" ? { args: chromiumArgs,
  ...(testGpuEffects && { channel: "chromium" }) } :
  browserName === "firefox" ? { firefoxUserPrefs: { "media.autoplay.default": 0, "media.peerconnection.ice.loopback": true } } : {});
const mediaIp = browserName === "firefox" ? Object.values(networkInterfaces()).flat()
  .find(address => address.family === "IPv4" && !address.internal)?.address : undefined;
const target = process.env.VC_BASE_URL;
const variants = process.env.VC_MODE ? [process.env.VC_MODE] : browserName === "chromium" ? ["direct", "udp", "tls"] : ["direct"];

async function checkCameraEffects(publisher, viewer) {
  await publisher.route("**/sdk/v1/background-gpu.mjs", async route => {
    const response = await route.fetch();
    const check = testGpuEffects ? `
      WebGL2RenderingContext.prototype.readPixels = () => { throw new Error("The GPU effect read pixels back to the CPU."); };
    ` : `
      const getContext = OffscreenCanvas.prototype.getContext;
      OffscreenCanvas.prototype.getContext = function (type, options) {
        return type === "webgl2" ? null : getContext.call(this, type, options);
      };
    `;
    await route.fulfill({ response, body: check + await response.text() });
  });
  await viewer.evaluate(() => {
    const camera = [...window.room.subscriptions.values()].find(item => item.kind === "camera");
    const video = document.createElement("video");
    video.muted = video.playsInline = true;
    video.srcObject = new MediaStream([window.room.remoteTracks.get(camera.mid)]);
    window.effectViewer = video;
    return video.play();
  });
  const backendPath = testGpuEffects ? "/sdk/v1/background-gpu.mjs" : "/sdk/v1/effects/tfjs-backend-wasm-simd.wasm";
  const backend = publisher.waitForResponse(response => response.ok() && new URL(response.url()).pathname === backendPath);
  await Promise.all([backend, publisher.evaluate(async testGpu => {
    const room = window.room;
    const { createBackgroundProcessor } = await import("/sdk/v1/background-effects.mjs");
    const image = document.createElement("canvas");
    image.width = image.height = 40;
    const context = image.getContext("2d");
    context.fillStyle = "#ff00ff";
    context.fillRect(0, 0, 40, 40);
    const file = await new Promise(resolve => image.toBlob(resolve));
    const raw = room.localStream.getVideoTracks()[0];
    const device = raw.clone();
    window.cleanup.push(() => device.stop());
    Object.defineProperty(navigator.mediaDevices, "getUserMedia", {
      configurable: true, value: async () => new MediaStream([device.clone()])
    });
    if (!testGpu) {
      const result = await room.setCameraProcessor(createBackgroundProcessor({ mode: "blur", acceleration: "gpu" }))
        .then(() => null, error => error);
      if (!result?.message.includes("hardware-accelerated WebGL2") || room.localStream.getVideoTracks()[0] !== raw) {
        throw new Error("An unavailable GPU displaced the active camera or failed to reject GPU-only processing");
      }
    }
    const acceleration = testGpu ? "gpu" : "auto";
    await room.setCameraProcessor(createBackgroundProcessor({ mode: "blur", acceleration }));
    if (room.localStream.getVideoTracks()[0] === raw) throw new Error("Blur did not replace the camera track");
    await room.setCameraProcessor(createBackgroundProcessor({ mode: "blur", strength: "portrait", acceleration }));
    await room.setCameraProcessor(createBackgroundProcessor({ mode: "image", image: file, acceleration: testGpu ? "gpu" : "cpu" }));
    window.effectTrack = room.localStream.getVideoTracks()[0];
    const accepted = await room.setCameraProcessor(() => { throw new Error("Effect failed"); })
      .then(() => true, () => false);
    if (accepted || room.localStream.getVideoTracks()[0] !== window.effectTrack)
      throw new Error("Failed effect displaced the active camera");
    await room.setCamera(true, "another-camera");
    if (raw.readyState !== "ended" || window.effectTrack.readyState !== "ended")
      throw new Error("Camera switch left previous tracks running");
    window.effectTrack = room.localStream.getVideoTracks()[0];
  }, testGpuEffects)]);
  await viewer.waitForFunction(() => {
    const canvas = document.createElement("canvas");
    canvas.width = canvas.height = 1;
    const context = canvas.getContext("2d");
    context.drawImage(window.effectViewer, 0, 0, 1, 1);
    const [red, green, blue] = context.getImageData(0, 0, 1, 1).data;
    return red > 220 && green < 40 && blue > 220;
  }, null, { timeout: 20000 });
}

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
        if (browserName === "chromium" && !target) await checkCameraEffects(a, b);
        await a.evaluate(() => window.room.ws.close());
        await a.waitForFunction(() => window.room.status === "connected" && window.room.reconnects === 1);
        if (browserName === "chromium" && !target) {
          assert(await a.evaluate(async () => {
            const room = window.room;
            const saved = window.effectTrack;
            if (room.localStream.getVideoTracks()[0] !== saved) return false;
            let start;
            const started = new Promise(resolve => { start = resolve; });
            const pending = room.setCameraProcessor((input, { signal }) => new Promise((resolve, reject) => {
              signal.addEventListener("abort", () => reject(signal.reason), { once: true });
              start();
            })).then(() => false, error => error.name === "AbortError");
            await started;
            await room.setCamera(false);
            if (!await pending || saved.readyState !== "ended" || room.localStream.getVideoTracks().length) return false;
            await room.setCamera(true);
            const processed = room.localStream.getVideoTracks()[0];
            await room.setCameraProcessor(null);
            return processed.readyState === "ended" && room.localStream.getVideoTracks()[0].readyState === "live";
          }));
        }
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
