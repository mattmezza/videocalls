const audioSlots = 10;
const cameraSlots = 10;

const errors = {
  join_unauthorized: "This join link expired or access was removed.",
  room_waiting: "The call is waiting for a media server.",
  room_at_capacity: "This call is full.",
  capacity_unavailable: "The server has no capacity for this call.",
  media_node_unavailable: "The call server is unavailable.",
  control_unavailable: "The call server could not verify your access. Try again shortly.",
  unsupported_offer_or_media_capacity: "This connection could not negotiate Opus and VP8.",
  media_transport_failed: "The encrypted media connection failed.",
  presenter_already_sharing: "Someone else is already presenting.",
  screen_not_permitted: "You do not have permission to present.",
  room_closed: "The host closed or moved the call.",
  participant_removed: "The host removed you from the call.",
  session_replaced: "You joined this call from another window."
};

class CallError extends Error {
  constructor(code, message = errors[code] || "The call could not complete this action.") {
    super(message);
    this.name = "VideocallsError";
    this.code = code;
  }
}

export function preflight() {
  const media = globalThis.navigator?.mediaDevices;
  const policy = globalThis.document?.permissionsPolicy || globalThis.document?.featurePolicy;
  const allowed = name => policy?.allowsFeature ? policy.allowsFeature(name) : null;
  return {
    secureContext: Boolean(globalThis.isSecureContext),
    webrtc: typeof globalThis.RTCPeerConnection === "function",
    capture: Boolean(media?.getUserMedia),
    screenCapture: Boolean(media?.getDisplayMedia),
    cameraPolicy: allowed("camera"),
    microphonePolicy: allowed("microphone"),
    displayPolicy: allowed("display-capture")
  };
}

export async function preview({ microphone = true, camera = true } = {}) {
  if (!microphone && !camera) return new MediaStream();
  if (!navigator.mediaDevices?.getUserMedia) {
    throw new CallError("capture_unavailable", "Camera and microphone access requires a secure page.");
  }
  try {
    return await navigator.mediaDevices.getUserMedia({
      audio: microphone === true ? { echoCancellation: true, noiseSuppression: true, autoGainControl: true } : microphone,
      video: camera === true ? { width: { ideal: 1280 }, height: { ideal: 720 } } : camera
    });
  } catch (error) {
    if (error.name === "NotAllowedError") {
      throw new CallError("capture_permission_denied", "Allow camera or microphone access in your browser to use it.");
    }
    if (error.name === "NotFoundError") {
      throw new CallError("device_not_found", "The selected camera or microphone was not found.");
    }
    throw error;
  }
}

function codecs(transceiver, kind) {
  const available = globalThis.RTCRtpReceiver?.getCapabilities?.(kind)?.codecs;
  if (!available || !transceiver.setCodecPreferences) return;
  const mimeType = kind === "audio" ? "audio/opus" : "video/vp8";
  const selected = available.filter(codec => codec.mimeType.toLowerCase() === mimeType);
  if (!selected.length) throw new CallError("codec_unavailable", `The browser does not offer ${mimeType}.`);
  transceiver.setCodecPreferences(selected);
}

function deferred() {
  let resolve, reject;
  const promise = new Promise((yes, no) => { resolve = yes; reject = no; });
  return { promise, resolve, reject };
}

function detailEvent(type, detail) {
  return new CustomEvent(type, { detail });
}

class Room extends EventTarget {
  constructor(config, options) {
    super();
    this.config = config;
    this.options = options;
    this.callId = options.callId;
    this.participants = new Map();
    this.subscriptions = new Map();
    this.remoteTracks = new Map();
    this.localStream = new MediaStream();
    this.status = "connecting";
    this.permissions = 0;
    this.generation = 0;
    this.speaker = null;
    this.reconnects = 0;
    this.abort = new AbortController();
    this.visibility = { tiles: [], hidden: false };
    this.timers = new Set();
    this.cameraDemand = 7;
    this.cameraProcessor = options.cameraProcessor || null;
    this.cameraChanges = Promise.resolve();
    this.cameraRevision = 0;
    this.started = performance.now();
    this.captureEvents = new AbortController();
    navigator.mediaDevices?.addEventListener?.("devicechange", () => this.dispatchEvent(new Event("devices")),
      { signal: this.captureEvents.signal });
    document.addEventListener("visibilitychange", () => {
      this.setVisibleTiles(this.visibility.tiles, { hidden: document.hidden });
      if (!document.hidden && this.pc?.connectionState === "failed") this.queueReconnect();
    }, { signal: this.captureEvents.signal });
    globalThis.addEventListener("online", () => {
      if (this.status !== "connected") this.queueReconnect();
    }, { signal: this.captureEvents.signal });
  }

  setStatus(status) {
    if (this.status === status) return;
    this.status = status;
    this.dispatchEvent(detailEvent("status", status));
  }

  send(type, body = {}) {
    if (this.ws?.readyState !== WebSocket.OPEN) return false;
    this.ws.send(JSON.stringify({ type, ...body }));
    return true;
  }

  timer(callback, ms) {
    const id = setTimeout(() => {
      this.timers.delete(id);
      callback();
    }, ms);
    this.timers.add(id);
    return id;
  }

  clear(id) {
    clearTimeout(id);
    this.timers.delete(id);
  }

  async initialize() {
    const input = this.options.stream || await preview({
      microphone: this.options.microphone ?? true,
      camera: this.options.camera ?? true
    });
    for (const track of input.getAudioTracks()) this.addLocalTrack(track);
    const [camera, ...extra] = input.getVideoTracks();
    extra.forEach(track => track.stop());
    if (camera) await this.replaceCamera(camera, this.cameraProcessor);
    await this.connect();
    return this;
  }

  addLocalTrack(track) {
    this.localStream.addTrack(track);
    track.addEventListener("ended", () => {
      this.localStream.removeTrack(track);
      this.publish();
      this.dispatchEvent(new Event("local-track"));
    }, { once: true, signal: this.captureEvents.signal });
  }

  async connect() {
    const credentials = await this.config.getJoinCredentials({ callId: this.callId, signal: this.abort.signal });
    if (this.abort.signal.aborted) return;
    if (!credentials?.token || !credentials?.signalingUrl) throw new CallError("invalid_join_credentials");
    const signalingUrl = new URL(credentials.signalingUrl, location.href);
    if (signalingUrl.protocol !== "wss:" && !(signalingUrl.protocol === "ws:" &&
        ["127.0.0.1", "localhost", "[::1]"].includes(signalingUrl.hostname))) {
      throw new CallError("insecure_signaling", "Call signaling requires a secure WebSocket.");
    }

    const pc = this.pc = new RTCPeerConnection({
      bundlePolicy: "max-bundle",
      iceServers: credentials.iceServers || [],
      iceTransportPolicy: this.options.iceTransportPolicy || "all"
    });
    const ws = this.ws = new WebSocket(signalingUrl);
    const ready = deferred();
    const timeout = this.timer(() => ready.reject(new CallError("connect_timeout", "The call server did not connect in time.")), 23000);
    let chain = Promise.resolve(), established = false;

    ws.onopen = () => this.send("join", { token: credentials.token });
    ws.onerror = () => {
      if (!established) ready.reject(new CallError("signaling_unavailable", "Could not connect to the call server."));
    };
    ws.onclose = () => {
      if (this.ws !== ws || this.status === "left") return;
      if (!established) ready.reject(new CallError("signaling_closed"));
      else this.queueReconnect();
    };
    ws.onmessage = event => {
      chain = chain.then(async () => {
        if (this.ws !== ws || this.status === "left") return;
        const msg = JSON.parse(event.data);
        await this.message(msg, pc);
        if (msg.type === "error" && msg.fatal) ready.reject(new CallError(msg.code));
      }).catch(error => {
        if (!established) ready.reject(error);
        else this.dispatchEvent(detailEvent("error", error));
      });
    };

    pc.onicecandidate = event => {
      if (this.pc === pc)
        this.send("candidate", { candidate: event.candidate?.toJSON() || null });
    };
    pc.onconnectionstatechange = () => {
      if (this.pc !== pc || this.status === "left") return;
      if (pc.connectionState === "connected") {
        this.clear(this.disconnectTimer);
        this.setStatus("connected");
        ready.resolve();
      } else if (pc.connectionState === "failed") {
        if (established) this.queueReconnect();
        else ready.reject(new CallError("media_transport_failed"));
      } else if (pc.connectionState === "disconnected" && established) {
        this.setStatus("reconnecting");
        this.clear(this.disconnectTimer);
        this.disconnectTimer = this.timer(() => this.queueReconnect(), 4000);
      }
    };
    pc.ontrack = event => {
      if (this.pc !== pc) return;
      const mid = event.transceiver.mid;
      this.remoteTracks.set(mid, event.track);
      const mapping = this.subscriptions.get(mid);
      if (mapping) this.dispatchEvent(detailEvent("track", { ...mapping, track: event.track }));
    };
    const cancel = () => ready.reject(new DOMException("Call closed", "AbortError"));
    this.abort.signal.addEventListener("abort", cancel, { once: true });
    try {
      await ready.promise;
      established = true;
      this.firstConnectMs ??= performance.now() - this.started;
    } finally {
      this.clear(timeout);
      this.abort.signal.removeEventListener("abort", cancel);
    }
  }

  async makeOffer(pc) {
    if (!(this.permissions & 1)) {
      for (const track of this.localStream.getAudioTracks()) {
        this.localStream.removeTrack(track);
        track.stop();
      }
    }
    const audio = this.localStream.getAudioTracks()[0];
    this.microphone = pc.addTransceiver(audio || "audio", { direction: "sendonly" });
    codecs(this.microphone, "audio");
    const encodings = [
      { rid: "l", scaleResolutionDownBy: 5, maxBitrate: 150000, maxFramerate: 15 },
      { rid: "m", scaleResolutionDownBy: 2, maxBitrate: 350000, maxFramerate: 24 },
      { rid: "h", scaleResolutionDownBy: 1, maxBitrate: 650000, maxFramerate: 30 }
    ];
    if (!(this.permissions & 2)) this.releaseCamera();
    const camera = this.cameraCapture?.track || "video";
    try {
      this.camera = pc.addTransceiver(camera, { direction: "sendonly", sendEncodings: encodings });
    } catch (error) {
      if (!(error instanceof TypeError) && error.name !== "NotSupportedError") throw error;
      this.camera = pc.addTransceiver(camera, {
        direction: "sendonly", sendEncodings: [{ maxBitrate: 400000, maxFramerate: 24 }]
      });
    }
    codecs(this.camera, "video");
    this.screen = pc.addTransceiver("video", {
      direction: "sendonly", sendEncodings: [{ maxBitrate: 2000000, maxFramerate: 15 }]
    });
    codecs(this.screen, "video");
    for (let i = 0; i < audioSlots + cameraSlots + 1; i++) {
      const kind = i < audioSlots ? "audio" : "video";
      codecs(pc.addTransceiver(kind, { direction: "recvonly" }), kind);
    }
    await pc.setLocalDescription(await pc.createOffer());
    if (this.pc !== pc) return;
    this.send("offer", { sdp: pc.localDescription.sdp, demand: Boolean(this.camera.sender.setParameters) });
    this.publish();
    this.send("visibility", this.visibility);
  }

  async message(msg, pc) {
    switch (msg.type) {
      case "joined":
        if (this.generation && this.generation !== msg.generation) this.dispatchEvent(detailEvent("generation", msg.generation));
        this.generation = msg.generation;
        this.permissions = msg.permissions;
        this.participants = new Map(msg.participants.map(p => [p.id, p]));
        this.dispatchEvent(new Event("participants"));
        await this.makeOffer(pc);
        break;
      case "answer":
        await pc.setRemoteDescription({ type: "answer", sdp: msg.sdp });
        break;
      case "candidate":
        await pc.addIceCandidate({ candidate: msg.candidate, sdpMid: msg.sdpMid });
        break;
      case "end-candidates":
        await pc.addIceCandidate(null);
        break;
      case "participant-joined":
      case "participant-updated":
        this.participants.set(msg.participant.id, msg.participant);
        this.dispatchEvent(detailEvent(msg.type, msg.participant));
        this.dispatchEvent(new Event("participants"));
        break;
      case "participant-left":
        this.participants.delete(msg.participant.id);
        this.dispatchEvent(detailEvent(msg.type, msg.participant));
        this.dispatchEvent(new Event("participants"));
        break;
      case "subscription": {
        const mapping = { mid: msg.mid, kind: msg.kind, participantId: msg.participantId };
        if (mapping.participantId) this.subscriptions.set(msg.mid, mapping);
        else this.subscriptions.delete(msg.mid);
        this.dispatchEvent(detailEvent("track", { ...mapping, track: this.remoteTracks.get(msg.mid) || null }));
        break;
      }
      case "speaker":
        if (this.speaker !== msg.participantId) {
          this.speaker = msg.participantId;
          this.dispatchEvent(detailEvent("speaker", this.speaker));
        }
        break;
      case "camera-demand":
        this.applyDemand(msg.mask);
        break;
      case "screen-acquired":
        this.screenRequest?.resolve();
        break;
      case "screen-ended":
        if (this.screenStream) await this.stopScreenShare();
        break;
      case "error": {
        const error = new CallError(msg.code);
        if (msg.code.startsWith("screen_") || msg.code === "presenter_already_sharing") this.screenRequest?.reject(error);
        if (["participant_removed", "session_replaced"].includes(msg.code)) this.leave();
        this.dispatchEvent(detailEvent("error", error));
        break;
      }
    }
  }

  publish() {
    this.send("publish-state", {
      audio: Boolean(this.localStream.getAudioTracks().some(track => track.enabled && track.readyState === "live")),
      camera: Boolean(this.localStream.getVideoTracks().some(track => track.enabled && track.readyState === "live"))
    });
  }

  applyDemand(mask) {
    this.cameraDemand = mask;
    this.clear(this.demandTimer);
    const update = async () => {
      const sender = this.camera?.sender;
      if (!sender || this.pc?.signalingState !== "stable") return;
      try {
        const parameters = sender.getParameters();
        if (!parameters.encodings?.length) return;
        for (let i = 0; i < parameters.encodings.length; i++)
          parameters.encodings[i].active = Boolean(this.cameraDemand & (1 << i));
        await sender.setParameters(parameters);
      } catch {
        this.dispatchEvent(detailEvent("capability", "cameraLayerControlUnavailable"));
      }
    };
    this.demandTimer = this.timer(update, mask ? 80 : 800);
  }

  setVisibleTiles(tiles, { hidden = false } = {}) {
    this.visibility = { tiles: tiles.slice(0, cameraSlots), hidden };
    this.send("visibility", this.visibility);
  }

  async setMicrophone(enabled, deviceId) {
    if (this.status === "left") throw new CallError("call_closed");
    if (enabled && !(this.permissions & 1)) throw new CallError("publish_not_permitted");
    const sender = this.microphone?.sender;
    const previous = this.localStream.getAudioTracks()[0];
    if (previous && !deviceId) {
      previous.enabled = enabled;
    } else if (enabled) {
      const constraints = deviceId ? { deviceId: { exact: deviceId } } : true;
      const stream = await preview({ microphone: constraints, camera: false });
      const [next] = stream.getAudioTracks();
      try {
        if (this.status === "left") throw new CallError("call_closed");
        await sender?.replaceTrack(next);
      } catch (error) {
        next.stop();
        throw error;
      }
      if (previous) {
        this.localStream.removeTrack(previous);
        previous.stop();
      }
      this.addLocalTrack(next);
    }
    this.publish();
    this.dispatchEvent(new Event("local-track"));
  }

  async setCamera(enabled, deviceId) {
    if (!enabled && this.status !== "left") {
      this.cameraRevision++;
      this.preparingCamera?.abort();
      if (this.cameraCapture) {
        this.releaseCamera();
        this.publish();
        this.dispatchEvent(new Event("local-track"));
      }
    }
    const revision = this.cameraRevision;
    return this.changeCamera(async () => {
      if (!enabled) return this.replaceCamera(null, this.cameraProcessor);
      if (revision !== this.cameraRevision) return;
      if (!(this.permissions & 2)) throw new CallError("publish_not_permitted");
      if (this.cameraCapture && !deviceId) {
        this.cameraCapture.input.enabled = this.cameraCapture.track.enabled = true;
        this.publish();
        this.dispatchEvent(new Event("local-track"));
        return;
      }
      const camera = deviceId ? { deviceId: { exact: deviceId } } : true;
      const stream = await preview({ microphone: false, camera });
      const [input] = stream.getVideoTracks();
      if (revision !== this.cameraRevision) return input.stop();
      return this.replaceCamera(input, this.cameraProcessor);
    });
  }

  async setCameraProcessor(processor) {
    if (processor !== null && typeof processor !== "function") throw new TypeError("Expected a camera processor or null");
    return this.changeCamera(async () => {
      if (processor === this.cameraProcessor) return;
      if (this.cameraCapture) await this.replaceCamera(this.cameraCapture.input, processor);
      this.cameraProcessor = processor;
    });
  }

  changeCamera(action) {
    const result = this.cameraChanges.then(() => {
      if (this.status === "left") throw new CallError("call_closed");
      return action();
    });
    this.cameraChanges = result.catch(() => {});
    return result;
  }

  releaseCamera(nextInput) {
    const previous = this.cameraCapture;
    if (!previous) return;
    this.cameraCapture = null;
    this.localStream.removeTrack(previous.track);
    if (previous.input !== nextInput) previous.input.stop();
    previous.cancel.abort();
    if (previous.track !== previous.input) previous.track.stop();
  }

  async replaceCamera(input, processor) {
    const previous = this.cameraCapture;
    const cancel = new AbortController();
    this.preparingCamera = cancel;
    const next = input ? { input, track: input, cancel } : null;
    const ownsInput = input && input !== previous?.input;
    const stopPendingInput = () => input.stop();
    const ended = error => {
      if (cancel.signal.aborted) return;
      cancel.abort(error);
      if (this.cameraCapture !== next) return;
      this.releaseCamera();
      this.publish();
      this.dispatchEvent(new Event("local-track"));
      if (error) this.dispatchEvent(detailEvent("error", error));
    };
    let sender;
    try {
      this.abort.signal.throwIfAborted();
      this.abort.signal.addEventListener("abort", () => cancel.abort(), { once: true, signal: cancel.signal });
      if (ownsInput) cancel.signal.addEventListener("abort", stopPendingInput, { once: true });
      if (input) {
        input.addEventListener("ended", () => ended(), { once: true, signal: cancel.signal });
        if (processor) {
          const output = await processor(input, { signal: cancel.signal, onError: ended });
          if (output?.kind !== "video" || output === input) {
            throw new TypeError("The camera processor must return a new video track");
          }
          next.track = output;
          output.enabled = input.enabled;
          output.addEventListener("ended", () => ended(), { once: true, signal: cancel.signal });
        }
        cancel.signal.throwIfAborted();
        if (input.readyState !== "live" || next.track.readyState !== "live") {
          throw new CallError("camera_track_ended", "The camera stopped before it could be published.");
        }
      }
      do {
        cancel.signal.throwIfAborted();
        if (next && this.generation && !(this.permissions & 2)) throw new CallError("publish_not_permitted");
        sender = this.camera?.sender;
        try {
          await sender?.replaceTrack(next?.track || null);
        } catch (error) {
          if (sender === this.camera?.sender) throw error;
        }
      } while (sender !== this.camera?.sender);
      cancel.signal.throwIfAborted();
      if (ownsInput) cancel.signal.removeEventListener("abort", stopPendingInput);
      this.releaseCamera(input);
      this.cameraCapture = next;
      if (next) this.localStream.addTrack(next.track);
      else cancel.abort();
      this.publish();
      if (previous || next) this.dispatchEvent(new Event("local-track"));
    } catch (error) {
      cancel.abort();
      if (ownsInput) input.stop();
      if (next?.track !== input) next?.track.stop();
      if (sender && sender === this.camera?.sender && sender.track === next?.track) {
        await sender.replaceTrack(this.cameraCapture?.track || null).catch(() => {});
      }
      throw error;
    } finally {
      this.preparingCamera = null;
    }
  }

  async startScreenShare({ mode = "detail" } = {}) {
    if (!(this.permissions & 4)) throw new CallError("screen_not_permitted");
    if (this.status !== "connected" || this.screenStream || this.screenRequest) throw new CallError("screen_unavailable");
    const devices = navigator.mediaDevices;
    if (!devices?.getDisplayMedia)
      throw new CallError("screen_unsupported", "Screen capture is unavailable on this device.");
    const request = this.screenRequest = deferred();
    let stream, timeout;
    try {
      stream = await devices.getDisplayMedia({
        audio: false,
        video: { width: { ideal: 1920 }, height: { ideal: 1080 }, frameRate: { ideal: mode === "motion" ? 30 : 12 } }
      });
      if (this.screenRequest !== request || this.status !== "connected") throw new CallError("screen_unavailable");
      const track = stream.getVideoTracks()[0];
      if (!track || track.readyState === "ended") throw new CallError("screen_unavailable");
      track.contentHint = mode === "motion" ? "motion" : "detail";
      timeout = this.timer(() => request.reject(new CallError("screen_timeout")), 4000);
      if (!this.send("screen", { action: "acquire" })) throw new CallError("screen_unavailable");
      await request.promise;
      const sender = this.screen.sender;
      const parameters = sender.getParameters();
      if (parameters.encodings?.length) {
        parameters.encodings[0].maxFramerate = mode === "motion" ? 30 : 15;
        await sender.setParameters(parameters).catch(() => {});
      }
      await sender.replaceTrack(track);
      this.screenStream = stream;
      track.addEventListener("ended", () => this.stopScreenShare(), { once: true });
      const renew = () => {
        if (this.screenStream === stream && this.send("screen", { action: "renew" }))
          this.leaseTimer = this.timer(renew, 4000);
      };
      renew();
      this.dispatchEvent(detailEvent("screen", true));
    } catch (error) {
      stream?.getTracks().forEach(track => track.stop());
      this.send("screen", { action: "release" });
      throw error;
    } finally {
      this.clear(timeout);
      if (this.screenRequest === request) this.screenRequest = null;
    }
  }

  async stopScreenShare() {
    this.clear(this.leaseTimer);
    const stream = this.screenStream;
    this.screenStream = null;
    if (this.screenRequest && !stream) {
      this.screenRequest.reject(new CallError("screen_unavailable"));
      this.screenRequest.promise.catch(() => {});
      this.screenRequest = null;
    }
    stream?.getTracks().forEach(track => track.stop());
    this.send("screen", { action: "release" });
    await this.screen?.sender.replaceTrack(null).catch(() => {});
    this.dispatchEvent(detailEvent("screen", false));
  }

  queueReconnect() {
    if (!this.firstConnectMs || this.reconnectTimer || this.reconnecting || this.status === "left") return;
    this.setStatus("reconnecting");
    this.reconnectTimer = this.timer(async () => {
      this.reconnectTimer = null;
      this.reconnecting = true;
      this.reconnects++;
      await this.stopScreenShare();
      this.closeTransport();
      try {
        await this.connect();
        this.retry = 0;
        this.reconnecting = false;
      } catch (error) {
        this.closeTransport();
        this.reconnecting = false;
        if (this.status === "left") return;
        this.dispatchEvent(detailEvent("error", error));
        this.retry = (this.retry || 0) + 1;
        if (this.retry < 6) this.queueReconnect();
        else this.setStatus("failed");
      }
    }, Math.min(10000, 350 * 2 ** (this.retry || 0)));
  }

  closeTransport() {
    const ws = this.ws, pc = this.pc;
    this.ws = this.pc = null;
    this.camera = null;
    ws?.close();
    pc?.close();
    this.subscriptions.clear();
    this.remoteTracks.clear();
    this.dispatchEvent(new Event("tracks-cleared"));
  }

  async diagnostics() {
    const stats = this.pc ? await this.pc.getStats() : [];
    const report = { state: this.status, ice: this.pc?.iceConnectionState,
      reconnects: this.reconnects, firstConnectMs: this.firstConnectMs, media: [], candidatePair: null };
    for (const stat of stats.values()) {
      if (["inbound-rtp", "outbound-rtp", "remote-inbound-rtp"].includes(stat.type)) {
        const row = {};
        for (const name of ["type", "kind", "bytesReceived", "bytesSent", "packetsLost", "packetsSent", "packetsReceived",
          "framesDecoded", "frameWidth", "frameHeight", "jitter", "roundTripTime", "rid"]) {
          if (stat[name] !== undefined) row[name] = stat[name];
        }
        report.media.push(row);
      }
      if (stat.type === "transport" && stat.selectedCandidatePairId) {
        const pair = stats.get(stat.selectedCandidatePairId);
        const local = stats.get(pair?.localCandidateId);
        const remote = stats.get(pair?.remoteCandidateId);
        report.candidatePair = { local: local?.candidateType, remote: remote?.candidateType,
          protocol: local?.relayProtocol || local?.protocol, rtt: pair?.currentRoundTripTime };
      }
    }
    return report;
  }

  leave() {
    if (this.status === "left") return;
    this.send("leave");
    this.setStatus("left");
    this.abort.abort();
    this.captureEvents.abort();
    for (const timer of this.timers) clearTimeout(timer);
    this.timers.clear();
    this.stopScreenShare();
    this.releaseCamera();
    for (const track of this.localStream.getTracks()) track.stop();
    this.closeTransport();
    this.participants.clear();
    this.dispatchEvent(new Event("participants"));
  }
}

function element(tag, attributes, text) {
  const el = document.createElement(tag);
  for (const [name, value] of Object.entries(attributes)) el.setAttribute(name, value);
  if (text) el.textContent = text;
  return el;
}

function button(label, action) {
  const el = element("button", { type: "button" }, label);
  el.onclick = action;
  return el;
}

export function mount(container, { room }) {
  const lifetime = new AbortController(), listen = { signal: lifetime.signal };
  const root = element("section", { class: "vc-call", "aria-label": "Video call" });
  const status = element("p", { class: "vc-status", role: "status" });
  const notice = element("p", { class: "vc-notice", role: "alert" });
  const grid = element("div", { class: "vc-grid" });
  const presentation = element("div", { class: "vc-presentation", hidden: "" });
  const controls = element("div", { class: "vc-controls" });
  const tiles = new Map(), audio = new Map(), pending = new Map();
  const local = element("video", { autoplay: "", playsinline: "", muted: "" });
  local.srcObject = room.localStream;
  local.muted = true;
  let pinned, scheduled, presentationTrack;
  const self = element("figure", { class: "vc-tile" });
  self.append(local, element("figcaption", {}, "You"));
  grid.append(self);
  root.append(status, notice, presentation, grid, controls);
  container.append(root);

  const showError = error => { notice.textContent = error.message || String(error); };
  const perform = action => async () => {
    notice.textContent = "";
    try { await action(); } catch (error) { showError(error); }
  };
  const audioButton = button("Mute microphone", perform(async () => {
    await room.setMicrophone(!room.localStream.getAudioTracks().some(track => track.enabled));
  }));
  const cameraButton = button("Turn camera off", perform(async () => {
    await room.setCamera(!room.localStream.getVideoTracks().length);
  }));
  const screenButton = button("Share screen", perform(async () => {
    if (room.screenStream) await room.stopScreenShare();
    else await room.startScreenShare();
  }));
  const audioUnlock = button("Enable call audio", perform(async () => {
    await Promise.all(Array.from(audio.values(), media => media.play()));
    audioUnlock.hidden = true;
  }));
  audioUnlock.hidden = true;
  const micDevices = element("select", { "aria-label": "Microphone" });
  const camDevices = element("select", { "aria-label": "Camera" });
  micDevices.onchange = perform(() => room.setMicrophone(true, micDevices.value));
  camDevices.onchange = perform(() => room.setCamera(true, camDevices.value));

  async function devices() {
    const list = await navigator.mediaDevices?.enumerateDevices?.().catch(() => []) || [];
    if (lifetime.signal.aborted) return;
    for (const [select, kind, label, track] of [
      [micDevices, "audioinput", "Microphone", room.microphone?.sender.track],
      [camDevices, "videoinput", "Camera", room.cameraCapture?.input]
    ]) {
      const options = [new Option(label, "")];
      for (const device of list.filter(item => item.kind === kind && item.deviceId))
        options.push(new Option(device.label || `${label} ${options.length}`, device.deviceId));
      select.replaceChildren(...options);
      select.value = track?.getSettings().deviceId || "";
      select.hidden = options.length < 2;
    }
  }

  function updateButtons() {
    const mic = room.localStream.getAudioTracks().some(track => track.enabled);
    const cam = room.localStream.getVideoTracks().some(track => track.enabled);
    audioButton.textContent = mic ? "Mute microphone" : "Unmute microphone";
    cameraButton.textContent = cam ? "Turn camera off" : "Turn camera on";
    screenButton.textContent = room.screenStream ? "Stop sharing" : "Share screen";
    audioButton.disabled = !(room.permissions & 1);
    cameraButton.disabled = !(room.permissions & 2);
    screenButton.disabled = !(room.permissions & 4) || !preflight().screenCapture;
    self.classList.toggle("vc-camera-off", !cam);
  }

  controls.append(audioButton, cameraButton, screenButton, micDevices, camDevices, audioUnlock,
    button("Leave call", () => room.leave()));
  function visible() {
    cancelAnimationFrame(scheduled);
    scheduled = requestAnimationFrame(() => {
      const tilesInView = Array.from(tiles, ([participantId, tile]) => {
        const bounds = tile.figure.getBoundingClientRect();
        const inView = bounds.height && bounds.width && bounds.bottom > 0 && bounds.right > 0 &&
          bounds.left < window.innerWidth && bounds.top < window.innerHeight;
        return inView ? { participantId, height: Math.max(1, Math.round(bounds.height)), pinned: pinned === participantId } : null;
      }).filter(Boolean).sort((a, b) => Number(b.pinned) - Number(a.pinned));
      room.setVisibleTiles(tilesInView, { hidden: document.hidden });
    });
  }

  const resize = typeof ResizeObserver === "function" ? new ResizeObserver(visible) : null;
  const intersections = typeof IntersectionObserver === "function" ? new IntersectionObserver(visible) : null;
  resize?.observe(root);
  const play = (media, track) => {
    if (media.srcObject?.getTracks()[0] === track) return;
    media.srcObject = track ? new MediaStream([track]) : null;
    if (track) media.play().catch(() => { if (track.kind === "audio") audioUnlock.hidden = false; });
  };

  function renderParticipants() {
    for (const [id, tile] of tiles) {
      if (room.participants.has(id)) continue;
      intersections?.unobserve(tile.figure);
      resize?.unobserve(tile.figure);
      tile.figure.remove();
      tiles.delete(id);
      if (pinned === id) pinned = undefined;
    }
    for (const participant of room.participants.values()) {
      let tile = tiles.get(participant.id);
      if (!tile) {
        const figure = element("figure", { class: "vc-tile" });
        const video = element("video", { autoplay: "", playsinline: "", muted: "" });
        video.muted = true;
        const pin = button("Pin", () => {
          pinned = pinned === participant.id ? undefined : participant.id;
          renderParticipants();
        });
        figure.append(video, element("figcaption", {}, participant.id), pin);
        grid.append(figure);
        tile = { figure, video, pin };
        tiles.set(participant.id, tile);
        intersections?.observe(figure);
        resize?.observe(figure);
      }
      tile.figure.classList.toggle("vc-camera-off", !participant.camera);
      tile.figure.classList.toggle("vc-pinned", pinned === participant.id);
      tile.figure.classList.toggle("vc-speaker", room.speaker === participant.id);
      tile.pin.textContent = pinned === participant.id ? "Unpin" : "Pin";
      tile.pin.setAttribute("aria-label", `${tile.pin.textContent} ${participant.id}`);
    }
    visible();
  }

  function renderTracks() {
    const active = new Set(), cameras = new Map();
    let screen;
    for (const [mid, mapping] of pending) {
      if (!mapping.participantId || !mapping.track) continue;
      if (mapping.kind === "audio") {
        active.add(mid);
        let el = audio.get(mid);
        if (!el) {
          el = element("audio", { autoplay: "" });
          audio.set(mid, el);
          root.append(el);
        }
        play(el, mapping.track);
      } else if (mapping.kind === "screen") {
        screen = mapping;
      } else {
        cameras.set(mapping.participantId, mapping.track);
      }
    }
    for (const [mid, media] of audio) {
      if (active.has(mid)) continue;
      play(media, null);
      media.remove();
      audio.delete(mid);
    }
    for (const [id, tile] of tiles)
      play(tile.video, cameras.get(id));
    if (screen?.track !== presentationTrack) {
      presentationTrack = screen?.track;
      presentation.hidden = !screen;
      presentation.replaceChildren();
      if (screen) {
        const video = element("video", { autoplay: "", playsinline: "" });
        video.muted = true;
        presentation.append(video, element("p", {}, `${screen.participantId} is presenting`));
        play(video, screen.track);
      }
    }
  }

  const state = () => {
    status.textContent = {
      connected: "Connected", connecting: "Connecting media…", reconnecting: "Reconnecting media…",
      failed: "The connection could not recover.", left: "You left the call."
    }[room.status];
    if (room.status === "connected") notice.textContent = "";
  };
  room.addEventListener("status", state, listen);
  room.addEventListener("error", event => showError(event.detail), listen);
  room.addEventListener("participants", () => { renderParticipants(); renderTracks(); }, listen);
  room.addEventListener("local-track", () => { updateButtons(); devices(); }, listen);
  room.addEventListener("devices", devices, listen);
  room.addEventListener("screen", updateButtons, listen);
  room.addEventListener("speaker", renderParticipants, listen);
  room.addEventListener("track", event => {
    if (event.detail.participantId) pending.set(event.detail.mid, event.detail);
    else pending.delete(event.detail.mid);
    renderTracks();
  }, listen);
  room.addEventListener("tracks-cleared", () => { pending.clear(); renderTracks(); }, listen);
  window.addEventListener("scroll", visible, { ...listen, capture: true, passive: true });
  window.addEventListener("resize", visible, listen);
  document.addEventListener("visibilitychange", visible, listen);
  state();
  devices();
  updateButtons();
  renderParticipants();
  for (const [mid, mapping] of room.subscriptions)
    pending.set(mid, { ...mapping, track: room.remoteTracks.get(mid) });
  renderTracks();

  return () => {
    lifetime.abort();
    resize?.disconnect();
    intersections?.disconnect();
    cancelAnimationFrame(scheduled);
    for (const media of root.querySelectorAll("audio,video")) media.srcObject = null;
    root.remove();
  };
}

export function createVideocalls(config) {
  if (typeof config?.getJoinCredentials !== "function") throw new TypeError("getJoinCredentials is required");
  return {
    preflight,
    preview,
    mount,
    async join(options) {
      if (typeof options?.callId !== "string" || !options.callId.length) throw new TypeError("callId is required");
      if (options.cameraProcessor != null && typeof options.cameraProcessor !== "function") {
        throw new TypeError("Expected a camera processor or null");
      }
      if (!preflight().webrtc) throw new CallError("webrtc_unavailable", "This browser cannot create a WebRTC connection.");
      const room = new Room(config, options);
      try {
        return await room.initialize();
      } catch (error) {
        room.leave();
        throw error;
      }
    }
  };
}
