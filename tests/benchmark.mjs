import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { stat, readFile } from "node:fs/promises";
import { arch, cpus, release, version } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { chromium } from "playwright";
import { connectLivekit, livekitProxy } from "./livekit.mjs";
import { closePage, connect, createExternalRoom, decoded, endExternalRoom, fixture, waitNoPeers } from "./fixtures.mjs";

const count = Number(process.env.VC_CLIENTS || 10);
const seconds = Number(process.env.VC_DURATION || 20);
const cpu = process.env.VC_CPU;
const relay = process.env.VC_RELAY;
const binary = process.env.VC_BINARY || "./build/videocalls";
const livekit = process.env.VC_LIVEKIT_HOST;
const target = livekit ? "https://calls.test:8443" : process.env.VC_BASE_URL;
const key = process.env.VC_METRICS_KEY || process.env.VC_API_KEY;
const room = process.env.VC_ROOM || `bench-${Date.now()}`;
const churn = process.env.VC_CHURN === "1";
const limitDownlink = process.env.VC_SCENARIO === "limited";
const visible = Math.min(count - 1, 10);
assert(Number.isInteger(count) && count >= 2 && count <= 100);
assert(Number.isInteger(seconds) && seconds >= 4);
assert(!limitDownlink || process.env.VC_TEST_NAMESPACE === "1", "Run the limited scenario with tests/network.sh");
const startup = performance.now();
const server = target ? { baseUrl: target, close: async () => {}, logs: () => "" } :
  await fixture(binary, { seats: Math.max(24, count), cpu, relay });
const startupMs = target ? null : performance.now() - startup;
const proxy = livekit ? await livekitProxy({ host: livekit, port: 7880, cert: "/fixture/cert.pem", key: "/fixture/key.pem" }) : null;
const connectClient = livekit ? connectLivekit : connect;
const launch = { args: ["--autoplay-policy=no-user-gesture-required", "--ignore-certificate-errors",
  "--disable-background-timer-throttling", "--disable-renderer-backgrounding", "--disable-backgrounding-occluded-windows"] };
const browser = await chromium.launch(launch);
const pages = [], samples = [];
let sampling;
const intervalMs = 1000;

async function linux() {
  if (!server.pid) return {};
  const status = await readFile(`/proc/${server.pid}/status`, "utf8").catch(() => "");
  const children = (await readFile(`/proc/${server.pid}/task/${server.pid}/children`, "utf8").catch(() => ""))
    .trim().split(/\s+/).filter(Boolean);
  let rss = Number(status.match(/^VmRSS:\s+(\d+)/m)?.[1] || 0);
  let cpuTicks = 0;
  for (const pid of [server.pid, ...children]) {
    const stat = await readFile(`/proc/${pid}/stat`, "utf8").catch(() => "");
    const fields = stat.slice(stat.lastIndexOf(")") + 2).split(" ");
    cpuTicks += (Number(fields[11]) || 0) + (Number(fields[12]) || 0);
    if (pid !== server.pid) {
      const child = await readFile(`/proc/${pid}/status`, "utf8").catch(() => "");
      rss += Number(child.match(/^VmRSS:\s+(\d+)/m)?.[1] || 0);
    }
  }
  return { processTreeRssKiB: rss, processTreeCpuTicks: cpuTicks };
}

async function sample() {
  const headers = key ? { Authorization: `Bearer ${key}` } : {};
  const response = await fetch(livekit ? `http://${livekit}:6789/metrics` : new URL("/metrics", server.baseUrl), { headers });
  if (!response.ok) throw new Error(`Metrics HTTP ${response.status}`);
  const lines = (await response.text()).split("\n");
  const metrics = Object.fromEntries(lines.filter(line => livekit ? /^livekit_.*(bytes|packets|cpu|rooms)/.test(line) :
      line.startsWith("videocalls_"))
    .map(line => { const [name, value] = line.split(" "); return [name, Number(value)]; }));
  return { timeMs: Math.round(performance.now() - startup), ...await linux(), ...metrics };
}

async function layout(churn = 0) {
  return Promise.all(pages.map((page, index) => page.evaluate(({ index, count, churn }) => {
    const tiles = [];
    for (let i = 1; i <= count; i++) {
      const peer = (index + i + churn) % count;
      if (peer === index) continue;
      tiles.push({ participantId: `peer-${peer}`, height: i === 1 ? 600 : 180, pinned: i === 1 });
    }
    window.room.setVisibleTiles(tiles);
  }, { index, count, churn })));
}

async function cameraSelections() {
  return Promise.all(pages.map(page => page.evaluate(() => [...window.room.subscriptions.values()]
    .filter(item => item.kind === "camera").map(item => item.participantId).sort())));
}

async function mediaSnapshot() {
  return Promise.all(pages.map(page => page.evaluate(async () => {
    const inbound = (await window.room.diagnostics()).media.filter(row => row.type === "inbound-rtp");
    const video = inbound.filter(row => row.kind === "video" && row.framesDecoded > 2);
    const screens = video.filter(row => row.frameWidth >= 1920 && row.frameHeight >= 1080).length;
    const audio = inbound.filter(row => row.kind === "audio" && row.packetsReceived > 4);
    return { cameras: video.length - screens, screens, audio: audio.length,
      audioPackets: audio.reduce((sum, row) => sum + row.packetsReceived, 0),
      audioPacketsLost: audio.reduce((sum, row) => sum + (row.packetsLost || 0), 0),
      cameraSubscriptions: [...window.room.subscriptions.values()].filter(item => item.kind === "camera").length };
  })));
}

function percentile(values, q) {
  const ordered = values.slice().sort((a, b) => a - b);
  return ordered[Math.max(0, Math.ceil(ordered.length * q) - 1)];
}

try {
  if (target && !livekit) await createExternalRoom(server.baseUrl, room, count);
  samples.push(await sample());
  sampling = setInterval(() => sample().then(value => samples.push(value)).catch(error => console.error(error.message)), intervalMs);
  const starts = [];
  const settings = { room, seats: count, relay, external: Boolean(target), playback: true, width: 1280, height: 720 };
  for (let i = 0; i < count; i += 8) {
    const batch = await Promise.all(Array.from({ length: Math.min(8, count - i) }, () => browser.newPage()));
    pages.push(...batch);
    starts.push(...await Promise.all(batch.map((page, n) =>
      connectClient(page, server.baseUrl, `peer-${i + n}`, settings))));
  }
  const mediaStart = performance.now();
  await layout();
  const firstMedia = await Promise.all(pages.map(async page => {
    await decoded(page, { timeout: 25000 });
    return performance.now() - mediaStart;
  }));
  await Promise.all(pages.map(page => decoded(page, { video: visible, audio: Math.min(visible, 10), timeout: 45000 })));
  await pages[0].evaluate(() => window.room.startScreenShare());
  await Promise.all(pages.slice(1).map(page => decoded(page, { screen: true, timeout: 25000 })));
  const initialSelections = await cameraSelections();
  let bandwidth;
  if (limitDownlink) {
    await sleep(2000);
    const before = await mediaSnapshot();
    execFileSync("tc", ["qdisc", "add", "dev", "eth0", "ingress"]);
    try {
      execFileSync("tc", ["filter", "add", "dev", "eth0", "parent", "ffff:", "protocol", "ip", "prio", "1",
        "u32", "match", "ip", "protocol", "17", "0xff", "police", "rate", "4mbit", "burst", "64k", "drop", "flowid", ":1"]);
      await sleep(seconds * 1000);
      bandwidth = { before, limited: await mediaSnapshot() };
    } finally {
      execFileSync("tc", ["qdisc", "del", "dev", "eth0", "ingress"]);
    }
    await sleep(8000);
    bandwidth.afterEightSeconds = await mediaSnapshot();
  } else {
    await sleep(seconds * 1000);
  }
  const withScreen = (await mediaSnapshot()).slice(1);
  let participantsRejoined = 0;
  if (churn) {
    const index = count - 1;
    await closePage(pages[index]);
    pages[index] = await browser.newPage();
    await connectClient(pages[index], server.baseUrl, `peer-${index}`, settings);
    participantsRejoined++;
  }
  await layout(3);
  await sleep(2000);
  if (churn) await decoded(pages[count - 1], { screen: true });
  const selections = await cameraSelections();
  const reports = await Promise.all(pages.map(page => page.evaluate(async () => ({
    ...await window.room.diagnostics(),
    subscribedCameras: [...window.room.subscriptions.values()].filter(item => item.kind === "camera").length
  }))));
  assert(reports.every(report => report.subscribedCameras <= visible), "server subscription limits");
  assert(selections.every(list => new Set(list).size === list.length), "duplicate camera subscription");
  const viewersWithFullLayout = selections.filter(list => list.length === visible).length;
  const viewersWithChangedLayout = selections.filter((list, i) => list.join() !== initialSelections[i].join()).length;
  if (count > 11) assert(viewersWithChangedLayout > 0, "camera selection did not rotate");
  const joinTimes = starts.map(report => report.firstConnectMs);
  const summary = {
    host: { os: version(), kernel: release(), arch: arch(),
      cpu: cpus()[0].model, logicalCpus: cpus().length, affinity: cpu || null,
      serverPlacement: target ? "external" : "same host as generator" },
    buildBytes: target ? null : (await stat(binary)).size,
    browser: browser.version(), publishers: count, cameraSlots: visible, screenShares: 1, durationSeconds: seconds,
    startupMs, joinMs: { p50: percentile(joinTimes, .5), p95: percentile(joinTimes, .95) },
    elapsedFromLayoutToFirstMediaMs: { p50: percentile(firstMedia, .5), p95: percentile(firstMedia, .95) },
    implementation: livekit ? "LiveKit v1.13.11" : "videocalls",
    relayFraction: reports.filter(report => report.candidatePair?.local === "relay").length / count,
    peakProcessTreeRssKiB: target ? null : Math.max(...samples.map(x => x.processTreeRssKiB || 0)),
    maxCameraSubscriptions: Math.max(...reports.map(x => x.subscribedCameras)),
    viewersWithFullLayout, viewersWithChangedLayout, participantsRejoined,
    viewersDecodingFullLayoutWithScreen: withScreen.filter(result => result.cameras >= visible && result.screens === 1).length
  };
  console.log(JSON.stringify({ summary, samples, reports, bandwidth }, null, 2));
} catch (error) {
  console.error(server.logs());
  throw error;
} finally {
  clearInterval(sampling);
  await Promise.all(pages.map(closePage));
  await browser.close();
  proxy?.close();
  if (target && !livekit) await endExternalRoom(server.baseUrl, room);
  else if (!livekit) await waitNoPeers(server.baseUrl).finally(server.close);
}
