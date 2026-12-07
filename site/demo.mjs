import { preflight, preview } from "./videocalls.mjs";
import { createBackgroundProcessor, supportsBackgroundEffects } from "./background-effects.mjs";
import { bindBackgroundControls } from "./background-controls.mjs";

const remote = document.getElementById("remote");
const placeholder = document.getElementById("demo-placeholder");
const state = document.getElementById("call-state");
const feedback = document.getElementById("demo-feedback");
const sourceLabel = document.getElementById("source");
const size = document.getElementById("size");
const start = document.getElementById("start");
const end = document.getElementById("end");
const camera = document.getElementById("camera");
const screen = document.getElementById("screen");
const background = document.getElementById("background");
background.hidden = !supportsBackgroundEffects();

const capabilities = preflight();
const sourceNames = { sample: "Sample video", camera: "Camera", screen: "Screen share" };
let call;

function update(stateName, message) {
  const labels = { idle: "Ready", connecting: "Connecting", connected: "Connected" };
  state.dataset.state = stateName;
  state.lastChild.textContent = ` ${labels[stateName]}`;
  feedback.textContent = message;
  syncControls();
}

function syncControls() {
  const active = state.dataset.state === "connected";
  const source = call?.source || "sample";
  start.disabled = Boolean(call) || !capabilities.webrtc;
  end.disabled = !call;
  camera.disabled = !active || call.pending || !capabilities.capture;
  screen.disabled = !active || call.pending || !capabilities.screenCapture;
  background.disabled = !active || call.pending || source !== "camera";
  camera.setAttribute("aria-pressed", source === "camera");
  screen.setAttribute("aria-pressed", source === "screen");
  camera.textContent = source === "camera" ? "Stop camera" : "Use camera";
  screen.textContent = source === "screen" ? "Stop sharing" : "Share screen";
  sourceLabel.textContent = sourceNames[source];
}

function updateSize() {
  const { videoWidth, videoHeight } = remote;
  size.textContent = videoWidth ? `${videoWidth} × ${videoHeight}` : "—";
  placeholder.hidden = Boolean(call && videoWidth);
}

function endCall(message) {
  if (!call) return;
  const session = call;
  call = undefined;
  session.abort.abort();
  clearTimeout(session.timeout);
  cancelAnimationFrame(session.frame);
  session.capture?.stop();
  session.sample?.stop();
  session.sender?.close();
  session.receiver?.close();
  remote.srcObject = null;
  size.textContent = "—";
  placeholder.hidden = false;
  update("idle", message);
}

function sampleVideo(session) {
  const canvas = document.createElement("canvas");
  const width = canvas.width = 960;
  const height = canvas.height = 540;
  const context = canvas.getContext("2d");
  const artwork = new Image();
  artwork.src = new URL("./sample.webp", import.meta.url);
  const firstFrame = performance.now();

  function draw(now) {
    const time = (now - firstFrame) / 1000;
    context.fillStyle = "#211c32";
    context.fillRect(0, 0, width, height);
    if (artwork.naturalWidth) {
      const scale = Math.max(width / artwork.naturalWidth, height / artwork.naturalHeight);
      const imageWidth = artwork.naturalWidth * scale;
      const imageHeight = artwork.naturalHeight * scale;
      context.drawImage(artwork, (width - imageWidth) / 2, (height - imageHeight) / 2, imageWidth, imageHeight);
    }
    context.fillStyle = "#211c32dc";
    context.fillRect(22, height - 58, 218, 36);
    context.fillStyle = "#fff";
    context.font = "17px system-ui";
    context.fillText(`Sample video · ${Math.floor(time)}s`, 35, height - 35);
    session.frame = requestAnimationFrame(draw);
  }

  draw(firstFrame);
  return canvas.captureStream(24);
}

function gatherIce(peer, signal) {
  signal.throwIfAborted();
  return new Promise((resolve, reject) => {
    if (peer.iceGatheringState === "complete") {
      resolve();
      return;
    }
    function complete() {
      if (peer.iceGatheringState !== "complete") return;
      peer.removeEventListener("icegatheringstatechange", complete);
      signal.removeEventListener("abort", cancel);
      resolve();
    }
    function cancel() { reject(signal.reason); }
    signal.addEventListener("abort", cancel, { once: true });
    peer.addEventListener("icegatheringstatechange", complete, { signal });
  });
}

async function startCall() {
  const session = { source: "sample", abort: new AbortController() };
  call = session;
  bindBackgroundControls(background, {
    createProcessor: createBackgroundProcessor,
    apply: async processor => {
      if (session.pending || session.source !== "camera") throw new Error("Turn on your camera to change its background.");
      session.pending = true;
      syncControls();
      try {
        await replaceFeed(session, session.capture, "camera", processor);
        session.processor = processor;
      } finally {
        session.pending = false;
        syncControls();
      }
    },
    feedback: message => { feedback.textContent = message; },
    signal: session.abort.signal
  });
  update("connecting", "Connecting two peers in your browser…");
  session.timeout = setTimeout(() => {
    endCall("The WebRTC connection timed out. Try starting the call again.");
  }, 15000);
  try {
    const stream = sampleVideo(session);
    session.sample = stream.getVideoTracks()[0];
    const sender = session.sender = new RTCPeerConnection({ iceServers: [] });
    const receiver = session.receiver = new RTCPeerConnection({ iceServers: [] });
    session.videoSender = sender.addTrack(session.sample, stream);
    receiver.addEventListener("track", event => {
      if (call !== session) return;
      remote.srcObject = event.streams[0];
      remote.play().catch(() => {});
    });
    receiver.addEventListener("connectionstatechange", () => {
      if (call !== session) return;
      if (receiver.connectionState === "connected") {
        clearTimeout(session.timeout);
        update("connected", "Sample video is playing over WebRTC.");
      }
      if (receiver.connectionState === "failed") endCall("The WebRTC connection failed. Try starting the call again.");
    });
    await sender.setLocalDescription(await sender.createOffer());
    await gatherIce(sender, session.abort.signal);
    await receiver.setRemoteDescription(sender.localDescription);
    await receiver.setLocalDescription(await receiver.createAnswer());
    await gatherIce(receiver, session.abort.signal);
    await sender.setRemoteDescription(receiver.localDescription);
  } catch (error) {
    if (call === session) endCall(error.message || "The WebRTC connection could not start.");
  }
}

async function replaceFeed(session, capture, source, processor) {
  let effect;
  try {
    let output = capture || session.sample;
    if (source === "camera" && processor) {
      effect = new AbortController();
      session.abort.signal.addEventListener("abort", () => effect.abort(), { once: true, signal: effect.signal });
      output = await processor(capture, {
        signal: effect.signal,
        onError(error) {
          effect.abort(error);
          if (call === session && session.effect === effect) endCall(error.message || "The camera background stopped.");
        }
      });
    }
    session.abort.signal.throwIfAborted();
    await session.videoSender.replaceTrack(output);
    session.abort.signal.throwIfAborted();
    session.effect?.abort();
    session.effect = effect;
  } catch (error) {
    effect?.abort();
    throw error;
  }
}

async function changeSource(source) {
  const session = call;
  if (!session || session.pending) return;
  if (session.source === source) source = "sample";
  session.pending = true;
  syncControls();
  let newTrack;
  try {
    if (source === "camera") {
      const stream = await preview({ camera: true, microphone: false });
      [newTrack] = stream.getVideoTracks();
    }
    if (source === "screen") {
      const stream = await navigator.mediaDevices.getDisplayMedia({
        audio: false,
        video: { width: { max: 1280 }, height: { max: 720 }, frameRate: { max: 30 } },
      });
      [newTrack] = stream.getVideoTracks();
    }
    if (call !== session) return;
    await replaceFeed(session, newTrack, source, session.processor);
    if (call !== session) return;
    session.capture?.stop();
    session.capture = newTrack;
    session.source = source;
    newTrack?.addEventListener("ended", () => {
      if (call === session && session.capture === newTrack) changeSource(source);
    }, { once: true });
    feedback.textContent = `${sourceNames[source]} is playing over WebRTC.`;
  } catch (error) {
    if (call !== session) return;
    feedback.textContent = error.name === "NotAllowedError"
      ? "Capture was declined. The current video continues playing."
      : (error.message || "Capture could not start.");
  } finally {
    if (session.capture !== newTrack) newTrack?.stop();
    session.pending = false;
    syncControls();
  }
}

start.addEventListener("click", startCall);
end.addEventListener("click", () => endCall("Call ended. Start another call to try again."));
camera.addEventListener("click", () => changeSource("camera"));
screen.addEventListener("click", () => changeSource("screen"));
remote.addEventListener("loadedmetadata", updateSize);
remote.addEventListener("resize", updateSize);
addEventListener("pagehide", () => endCall("The call ended when you left the page."));
if (!capabilities.webrtc) update("idle", "This browser does not provide WebRTC peer connections.");
else syncControls();
