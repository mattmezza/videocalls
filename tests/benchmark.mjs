import assert from "node:assert/strict";
import { stat, readFile } from "node:fs/promises";
import { arch, cpus, hostname, release, version } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { chromium } from "playwright";
import { closePage, connect, decoded, fixture, waitNoPeers } from "./fixtures.mjs";

const count = Number(process.env.VC_CLIENTS || 10);
const seconds = Number(process.env.VC_DURATION || 20);
const cpu = process.env.VC_CPU;
const relay = process.env.VC_RELAY;
const binary = process.env.VC_BINARY || "./build/videocalls";
const target = process.env.VC_BASE_URL;
const key = process.env.VC_METRICS_KEY;
const room = process.env.VC_ROOM || `bench-${Date.now()}`;
const visible = Math.min(count - 1, 10);
assert(Number.isInteger(count) && count >= 2 && count <= 100);
assert(Number.isInteger(seconds) && seconds >= 4);
const startup = performance.now();
const server = target ? { baseUrl: target, close: async () => {}, logs: () => "" } :
  await fixture(binary, { seats: Math.max(24, count), cpu, relay });
const startupMs = performance.now() - startup;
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
  const response = await fetch(new URL("/metrics", server.baseUrl), { headers });
  if (!response.ok) throw new Error(`Metrics HTTP ${response.status}`);
  const metrics = Object.fromEntries((await response.text()).split("\n").filter(line => line.startsWith("videocalls_"))
    .map(line => { const [name, value] = line.split(" "); return [name, Number(value)]; }));
  return { timeMs: Math.round(performance.now() - startup), ...await linux(), ...metrics };
}

async function layout(churn = 0) {
  return Promise.all(pages.map((page, index) => page.evaluate(({ index, count, churn }) => {
    const tiles = [];
    for (let i = 1; i < count; i++) {
      const peer = (index + i + churn) % count;
      if (peer === index) continue;
      tiles.push({ participantId: `peer-${peer}`, height: i === 1 ? 600 : 180, pinned: i === 1 });
    }
    window.room.setVisibleTiles(tiles);
  }, { index, count, churn })));
}

function percentile(values, q) {
  const ordered = values.slice().sort((a, b) => a - b);
  return ordered[Math.max(0, Math.ceil(ordered.length * q) - 1)];
}

try {
  samples.push(await sample());
  sampling = setInterval(() => sample().then(value => samples.push(value)).catch(error => console.error(error.message)), intervalMs);
  const starts = [];
  for (let i = 0; i < count; i += 8) {
    const batch = await Promise.all(Array.from({ length: Math.min(8, count - i) }, () => browser.newPage()));
    pages.push(...batch);
    starts.push(...await Promise.all(batch.map((page, n) =>
      connect(page, server.baseUrl, `peer-${i + n}`, { room, seats: count, relay, width: 1280, height: 720 }))));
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
  await sleep(seconds * 1000);
  await layout(3);
  await sleep(2000);
  const reports = await Promise.all(pages.map(page => page.evaluate(async () => ({
    ...await window.room.diagnostics(),
    subscribedCameras: [...window.room.subscriptions.values()].filter(item => item.kind === "camera").length
  }))));
  assert(reports.every(report => report.subscribedCameras <= visible), "server subscription limits");
  const joinTimes = starts.map(report => report.firstConnectMs);
  const summary = {
    host: { hostname: hostname(), os: version(), kernel: release(), arch: arch(),
      cpu: cpus()[0].model, logicalCpus: cpus().length, affinity: cpu || null,
      serverPlacement: target ? "external" : "same host as generator" },
    buildBytes: target ? null : (await stat(binary)).size,
    browser: browser.version(), publishers: count, cameraSlots: visible, screenShares: 1, durationSeconds: seconds,
    startupMs, joinMs: { p50: percentile(joinTimes, .5), p95: percentile(joinTimes, .95) },
    elapsedFromLayoutToFirstMediaMs: { p50: percentile(firstMedia, .5), p95: percentile(firstMedia, .95) },
    relayFraction: reports.filter(report => report.candidatePair?.local === "relay").length / count,
    peakProcessTreeRssKiB: Math.max(...samples.map(x => x.processTreeRssKiB || 0)),
    maxCameraSubscriptions: Math.max(...reports.map(x => x.subscribedCameras))
  };
  console.log(JSON.stringify({ summary, samples, reports }, null, 2));
} catch (error) {
  console.error(server.logs());
  throw error;
} finally {
  clearInterval(sampling);
  await Promise.all(pages.map(closePage));
  await browser.close();
  if (!target) await waitNoPeers(server.baseUrl).finally(server.close);
}
