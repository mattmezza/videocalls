import assert from "node:assert/strict";
import { spawn, execFileSync } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as sleep } from "node:timers/promises";

const processDebug = data => process.stderr.write(data);

export async function port() {
  const probe = createServer().listen(0, "127.0.0.1");
  await once(probe, "listening");
  const value = probe.address().port;
  await new Promise(resolve => probe.close(resolve));
  return value;
}

export async function fixture(binary, { relay, seats = 24, cpu, mediaIp } = {}) {
  const directory = await mkdtemp(join(tmpdir(), "videocalls-"));
  const config = JSON.parse(await readFile(new URL("../deploy/dev.json", import.meta.url)));
  const httpPort = await port();
  const baseUrl = `http://127.0.0.1:${httpPort}`;
  config.listen = `127.0.0.1:${httpPort}`;
  config.origin = baseUrl;
  config.database = join(directory, "rooms.db");
  if (mediaIp) config.mediaBind = config.mediaPublicIp = mediaIp;
  config.nodes[0].signalingUrl = `ws://127.0.0.1:${httpPort}/v1/signal`;
  config.profiles.standard.maxParticipantsPerRoom = seats;
  config.profiles.standard.egressBudgetMbps = 950;
  config.profiles.standard.ingressBudgetMbps = 150;
  config.profiles.standard.packetBudgetPps = 200000;
  if (relay) {
    const udp = await port(), tls = await port();
    const cert = join(directory, "cert.pem"), key = join(directory, "key.pem");
    execFileSync("openssl", ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
      "-out", cert, "-days", "1", "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
      { stdio: "ignore" });
    config.turnSecret = "local-test-turn-secret-never-use-online";
    config.turnConfig = join(directory, "turn.conf");
    await writeFile(config.turnConfig, [
      "listening-ip=127.0.0.1", "relay-ip=127.0.0.1", `listening-port=${udp}`, `tls-listening-port=${tls}`,
      "min-port=42000", "max-port=42127", "realm=videocalls.test", "use-auth-secret",
      `static-auth-secret=${config.turnSecret}`, `cert=${cert}`, `pkey=${key}`, "allow-loopback-peers",
      "no-dtls", "no-cli", "relay-threads=1", "total-quota=128", "user-quota=4", "bps-capacity=16000000", "max-bps=2000000"
    ].join("\n") + "\n", { mode: 0o600 });
    if (relay === "udp") config.nodes[0].turnUdpUrl = `turn:127.0.0.1:${udp}?transport=udp`;
    if (relay === "tls") config.nodes[0].turnTlsUrl = `turns:127.0.0.1:${tls}?transport=tcp`;
  }
  const path = join(directory, "config.json");
  await writeFile(path, JSON.stringify(config), { mode: 0o600 });
  const args = ["serve", "--config", path];
  const process = cpu !== undefined ? spawn("taskset", ["-c", String(cpu), binary, ...args]) : spawn(binary, args);
  let logs = "";
  const log = data => {
    logs = (logs + data.toString()).slice(-20000);
    if (globalThis.process.env.VC_DEBUG) processDebug(data);
  };
  process.stderr.on("data", log);
  process.stdout.on("data", log);
  const done = once(process, "close");
  async function close() {
    process.kill("SIGTERM");
    const timeout = setTimeout(() => process.kill("SIGKILL"), 13000).unref();
    await done;
    clearTimeout(timeout);
    await rm(directory, { recursive: true, force: true });
  }
  for (let i = 0; i < 100; i++) {
    if (process.exitCode !== null) break;
    const live = await fetch(baseUrl + "/readyz").catch(() => null);
    if (live?.ok) {
      if (relay) await sleep(400);
      return { baseUrl, close, logs: () => logs, pid: process.pid };
    }
    await sleep(50);
  }
  await close();
  throw new Error(`Server did not start\n${logs}`);
}

export async function connect(page, baseUrl, id, settings = {}) {
  await page.goto(baseUrl);
  return page.evaluate(async ({ id, settings }) => {
    const sdk = await import("/sdk/v1/videocalls.mjs");
    function visuals(width, height, fps, screen) {
      const canvas = document.createElement("canvas");
      canvas.width = width;
      canvas.height = height;
      const context = canvas.getContext("2d");
      let frame = 0;
      function draw() {
        context.fillStyle = screen ? "#0f141a" : "#285452";
        context.fillRect(0, 0, width, height);
        context.fillStyle = "#f1f5f6";
        context.font = `${screen ? 22 : 45}px monospace`;
        for (let i = 0; i < (screen ? 28 : 2); i++)
          context.fillText(screen ? `  ${i + 1}    WebRTC screen detail  ${id}   0123456789   sample frame ${frame}` : `${id}    ${frame}`,
            18, 55 + i * (screen ? 28 : 60));
        context.fillStyle = "#ff9460";
        context.fillRect((frame++ * 5) % (width - 80), height - 75, 80, 50);
      }
      draw();
      const timer = setInterval(draw, 1000 / fps);
      const stream = canvas.captureStream(fps);
      window.cleanup.push(() => clearInterval(timer));
      return stream;
    }
    window.cleanup = [];
    const trackStream = visuals(settings.width || 960, settings.height || 540, settings.fps || 20, false);
    const audio = new AudioContext();
    await audio.resume();
    const tone = audio.createOscillator(), destination = audio.createMediaStreamDestination(), gain = audio.createGain();
    tone.frequency.value = 280 + id.length * 23;
    gain.gain.value = 0.09;
    tone.connect(gain).connect(destination);
    tone.start();
    window.cleanup.push(() => audio.close());
    trackStream.addTrack(destination.stream.getAudioTracks()[0]);
    Object.defineProperty(navigator.mediaDevices, "getDisplayMedia", {
      configurable: true, value: async () => visuals(1920, 1080, 12, true)
    });
    const errors = window.callErrors = [];
    const calls = sdk.createVideocalls({
      async getJoinCredentials({ callId, signal }) {
        const response = await fetch("/demo/join", { method: "POST", signal,
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ callId, participantId: id, expectedParticipants: settings.seats || 10 }) });
        if (!response.ok) throw new Error(`Credential status ${response.status} ${await response.text()}`);
        return response.json();
      }
    });
    const room = window.room = await calls.join({ callId: settings.room || "test",
      stream: trackStream, iceTransportPolicy: settings.relay ? "relay" : "all" });
    if (settings.mount) {
      const form = document.querySelector("#join");
      if (form) form.hidden = true;
      window.dispose = calls.mount(document.querySelector("#call"), { room });
    }
    room.addEventListener("error", event => errors.push(event.detail.code || String(event.detail)));
    return room.diagnostics();
  }, { id, settings });
}

export async function decoded(page, { video = 1, audio = 1, screen = false, timeout = 16000 } = {}) {
  await page.waitForFunction(async ({ video, audio, screen }) => {
    const stats = (await window.room.diagnostics()).media.filter(row => row.type === "inbound-rtp");
    const videos = stats.filter(row => row.kind === "video" && row.framesDecoded > 2 &&
      (!screen || row.frameWidth >= 1280));
    const audios = stats.filter(row => row.kind === "audio" && row.packetsReceived > 4);
    return videos.length >= video && audios.length >= audio;
  }, { video, audio, screen }, { timeout });
}

export async function closePage(page) {
  await page.evaluate(() => {
    window.dispose?.();
    window.room?.leave();
    window.cleanup?.forEach(fn => fn());
  }).catch(() => {});
  await page.close();
}

export async function waitNoPeers(baseUrl) {
  for (let i = 0; i < 60; i++) {
    if ((await (await fetch(baseUrl + "/metrics")).text()).match(/^videocalls_peers 0$/m)) return;
    await sleep(100);
  }
  assert.fail("Peers were left in server state");
}
