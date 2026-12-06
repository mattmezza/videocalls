import { createHmac } from "node:crypto";
import { request } from "node:http";
import { createServer } from "node:https";
import { readFile } from "node:fs/promises";
import { routeMediaFixture } from "./fixtures.mjs";

export async function livekitProxy({ host, port, cert, key }) {
  const proxy = createServer({ cert: await readFile(cert), key: await readFile(key) }, (req, res) => {
    const upstream = request({ host, port, path: req.url, method: req.method, headers: req.headers }, response => {
      res.writeHead(response.statusCode, response.headers);
      response.pipe(res);
    });
    upstream.on("error", () => { res.writeHead(502).end(); });
    req.pipe(upstream);
  });
  proxy.on("upgrade", (req, socket, head) => {
    const upstream = request({ host, port, path: req.url, method: req.method, headers: req.headers });
    upstream.on("upgrade", (response, upstreamSocket, upstreamHead) => {
      const headers = [];
      for (let i = 0; i < response.rawHeaders.length; i += 2)
        headers.push(`${response.rawHeaders[i]}: ${response.rawHeaders[i + 1]}`);
      socket.write(`HTTP/1.1 101 Switching Protocols\r\n${headers.join("\r\n")}\r\n\r\n`);
      if (head.length) upstreamSocket.write(head);
      if (upstreamHead.length) socket.write(upstreamHead);
      socket.on("error", () => upstreamSocket.destroy());
      upstreamSocket.on("error", () => socket.destroy());
      socket.pipe(upstreamSocket).pipe(socket);
    });
    upstream.on("response", () => socket.destroy());
    upstream.on("error", () => socket.destroy());
    upstream.end();
  });
  await new Promise((resolve, reject) => {
    proxy.once("error", reject);
    proxy.listen(8443, "127.0.0.1", resolve);
  });
  return proxy;
}

function grant(id, room) {
  const encode = value => Buffer.from(JSON.stringify(value)).toString("base64url");
  const now = Math.floor(Date.now() / 1000);
  const payload = encode({ iss: process.env.VC_LIVEKIT_KEY, sub: id, nbf: now - 5, exp: now + 3600,
    video: { roomJoin: true, room, canPublish: true, canSubscribe: true } });
  const data = encode({ alg: "HS256", typ: "JWT" }) + "." + payload;
  return `${data}.${createHmac("sha256", process.env.VC_LIVEKIT_SECRET).update(data).digest("base64url")}`;
}

export async function connectLivekit(page, origin, id, settings) {
  await routeMediaFixture(page, origin);
  const entry = new URL("/__videocalls_test__", origin).href;
  await page.route(entry, route => route.fulfill({
    contentType: "text/html", body: "<!doctype html><title>LiveKit reference</title><main></main>"
  }));
  await page.goto(entry);
  await page.addScriptTag({ path: new URL("../node_modules/livekit-client/dist/livekit-client.umd.js", import.meta.url).pathname });
  return page.evaluate(async ({ id, settings, token, signalingUrl }) => {
    const { VideoQuality, VideoPreset, Room, RoomEvent, Track } = window.LivekitClient;
    const { makeMediaFixture } = await import("/__videocalls_media_fixture__.mjs");
    const fixture = await makeMediaFixture(id, settings);
    const room = new Room({ dynacast: true, adaptiveStream: false });
    room.on(RoomEvent.TrackSubscribed, track => {
      const media = track.attach();
      media.muted = true;
      media.playsInline = true;
      document.body.append(media);
      media.play().catch(() => {});
    });
    room.on(RoomEvent.TrackUnsubscribed, track => track.detach().forEach(media => media.remove()));

    const start = performance.now();
    await room.connect(signalingUrl, token, { autoSubscribe: false });
    await Promise.all([
      room.localParticipant.publishTrack(fixture.camera.getAudioTracks()[0], {
        source: Track.Source.Microphone, red: false, dtx: true, audioPreset: { maxBitrate: 45000 }
      }),
      room.localParticipant.publishTrack(fixture.camera.getVideoTracks()[0], {
        source: Track.Source.Camera, videoCodec: "vp8", backupCodec: false, simulcast: true,
        videoEncoding: { maxBitrate: 650000, maxFramerate: 30 },
        videoSimulcastLayers: [new VideoPreset(256, 144, 150000, 15), new VideoPreset(640, 360, 350000, 24)]
      })
    ]);

    let selections = [], presenting = false;
    const firstConnectMs = performance.now() - start;
    const pubs = () => [...room.remoteParticipants.values()].flatMap(p =>
      [...p.trackPublications.values()].map(pub => [p.identity, pub]));
    const apply = () => {
      const byId = new Map(selections.map(tile => [tile.participantId, tile]));
      const screenPresent = presenting || pubs().some(([, pub]) => pub.source === Track.Source.ScreenShare);
      for (const [identity, pub] of pubs()) {
        if (pub.source !== Track.Source.Camera) {
          pub.setSubscribed(true);
          continue;
        }
        const tile = byId.get(identity);
        pub.setSubscribed(Boolean(tile));
        if (tile) pub.setVideoQuality(tile.pinned ? VideoQuality.HIGH :
          screenPresent || tile.height < 240 ? VideoQuality.LOW : VideoQuality.MEDIUM);
      }
    };
    room.on(RoomEvent.TrackPublished, apply);
    room.on(RoomEvent.TrackUnpublished, apply);
    const allowed = ["type", "kind", "bytesReceived", "bytesSent", "packetsReceived", "packetsLost",
      "framesDecoded", "frameWidth", "frameHeight", "jitter"];

    window.room = {
      get subscriptions() {
        return new Map(pubs().filter(([, pub]) => pub.isSubscribed).map(([participantId, pub]) =>
          [pub.trackSid, { participantId, kind: pub.source === Track.Source.Camera ? "camera" : "other" }]));
      },
      setVisibleTiles(tiles) { selections = tiles.slice(0, 10); apply(); },
      async startScreenShare() {
        const track = fixture.screen().getVideoTracks()[0];
        track.contentHint = "detail";
        await room.localParticipant.publishTrack(track, {
          source: Track.Source.ScreenShare, videoCodec: "vp8", backupCodec: false, simulcast: false,
          screenShareEncoding: { maxBitrate: 2000000, maxFramerate: 15 }
        });
        presenting = true;
        apply();
      },
      async diagnostics() {
        const samples = await Promise.all(pubs().map(async ([, pub]) => {
          const result = await pub.track?.getRTCStatsReport();
          return [...result?.values() || []].filter(row => row.type === "inbound-rtp")
            .map(row => Object.fromEntries(allowed.filter(name => row[name] !== undefined).map(name => [name, row[name]])));
        }));
        return { state: room.state, firstConnectMs, media: samples.flat() };
      },
      leave() { room.disconnect(); }
    };
    return window.room.diagnostics();
  }, { id, settings, token: grant(id, settings.room), signalingUrl: origin.replace(/^https:/, "wss:") });
}
