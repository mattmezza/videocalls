import { createVideocalls, preview } from "/sdk/v1/videocalls.mjs";
import { createBackgroundProcessor, supportsBackgroundEffects } from "/sdk/v1/background-effects.mjs";
import { bindBackgroundControls } from "/background-controls.mjs";

const id = name => document.getElementById(name);
const form = id("join"), error = id("join-error"), player = id("preview");
const previewButton = id("preview-toggle"), joinButton = form.querySelector('[type="submit"]');
const diagnostics = id("diagnostics");
const background = id("background"), backgroundFeedback = id("background-feedback");
let previewStream, activeRoom, dispose;
const calls = createVideocalls({
  async getJoinCredentials({ callId, signal }) {
    const response = await fetch("/demo/join", {
      method: "POST", headers: { "Content-Type": "application/json" }, signal,
      body: JSON.stringify({ callId, participantId: id("name").value.trim() })
    });
    if (!response.ok) {
      const result = await response.json().catch(() => ({}));
      const messages = {
        capacity_unavailable: "This server is at call capacity.",
        room_ended: "This call has ended. Choose a new Call ID.",
        not_found: "The local demo is disabled. Ask your chat app for a call link."
      };
      throw new Error(messages[result.error] || "The call could not be joined.");
    }
    return response.json();
  }
});

function stopPreview() {
  previewStream?.getTracks().forEach(track => track.stop());
  previewStream = undefined;
  player.srcObject = null;
  previewButton.textContent = "Preview devices";
}

previewButton.onclick = async () => {
  error.textContent = "";
  if (previewStream) return stopPreview();
  if (!id("camera").checked && !id("microphone").checked) {
    error.textContent = "Select the microphone or camera to preview it.";
    return;
  }
  try {
    previewStream = await preview({ microphone: id("microphone").checked, camera: id("camera").checked });
    player.srcObject = previewStream;
    previewButton.textContent = "Stop preview";
  } catch (failure) {
    error.textContent = failure.message;
  }
};
form.addEventListener("change", event => {
  if (event.target.type === "checkbox") stopPreview();
});

form.onsubmit = async event => {
  event.preventDefault();
  joinButton.disabled = true;
  previewButton.disabled = true;
  error.textContent = "";
  const stream = previewStream;
  previewStream = undefined;
  player.srcObject = null;
  previewButton.textContent = "Preview devices";
  try {
    const room = await calls.join({
      callId: id("room").value.trim(), microphone: id("microphone").checked, camera: id("camera").checked, stream
    });
    activeRoom = room;
    form.hidden = true;
    diagnostics.hidden = false;
    dispose = calls.mount(id("call"), { room });
    const controls = new AbortController();
    background.hidden = !supportsBackgroundEffects() || !(room.permissions & 2);
    backgroundFeedback.textContent = "";
    bindBackgroundControls(background, {
      createProcessor: createBackgroundProcessor,
      apply: processor => room.setCameraProcessor(processor),
      feedback: message => { backgroundFeedback.textContent = message; },
      signal: controls.signal
    });
    room.addEventListener("status", () => {
      if (room.status !== "left") return;
      controls.abort();
      dispose();
      activeRoom = undefined;
      form.hidden = false;
      diagnostics.hidden = true;
      background.hidden = true;
      joinButton.focus();
    });
  } catch (failure) {
    stream?.getTracks().forEach(track => track.stop());
    error.textContent = failure.message;
  } finally {
    joinButton.disabled = false;
    previewButton.disabled = false;
  }
};

diagnostics.onclick = async () => {
  if (!activeRoom) return;
  const report = await activeRoom.diagnostics();
  const url = URL.createObjectURL(new Blob([JSON.stringify(report, null, 2)], { type: "application/json" }));
  const link = document.createElement("a");
  link.href = url;
  link.download = "videocalls-diagnostics.json";
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
};

addEventListener("pagehide", event => {
  if (event.persisted) return;
  activeRoom?.leave();
  stopPreview();
});
