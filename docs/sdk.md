# Browser SDK

The ESM module and the script-tag bundle expose `createVideocalls`,
`preflight`, `preview`, and `mount`. SDK assets can be served from the
videocalls executable or copied behind the chat application's own HTTPS
origin. Importing them grants no access to any call.

`getJoinCredentials({ callId, signal })` is called for each fresh connection,
including recovery. Return `{ signalingUrl, token, iceServers, generation }`.
Give the same chat participant a stable ID across retries. All joins include
a short-lived node-scoped token. Keep control API credentials in your backend.

## Capture and rendering

- `preview({ microphone, camera })` returns a `MediaStream` suitable for a muted inline video element. Pass it to `join({ callId, stream })` to reuse capture. The caller owns a stream until it is passed into join. The room stops owned tracks on leave.
- `room.setMicrophone(enabled, deviceId?)` and `room.setCamera(enabled, deviceId?)` switch devices with `replaceTrack`. Use `navigator.mediaDevices.enumerateDevices()` after capture permission to populate host controls. Without an explicit device the SDK uses the browser default.
- `room.setVisibleTiles([{ participantId, height, pinned }], { hidden })` replaces the viewer's camera selection. Pass frame height in CSS pixels. Put priority tiles first and report the document visibility. The server caps camera subscriptions at ten and applies the receiver's budget.
- `room.startScreenShare({ mode: "detail" })` uses a user gesture and the native source picker. Use `"motion"` for faster capture. Attach the action to a button activated by the user. A presenter whose connection is rebuilt must pick the source again. This version forwards screen video and microphone audio over distinct tracks. Screen source audio is outside the current implementation.
- `mount(container, { room })` returns a cleanup function for the UI. Separately call `room.leave()` to close the socket, release capture, and stop dispatching room events. The supplied UI uses inline video and offers a playback button if the browser blocks autoplay.
- On iOS and Android, the API feature-detects capture. Configure iframe `allow="camera; microphone; display-capture"` on any embedding host and make sure its Permissions Policy delegates the required features. Preflight reports supported APIs and policy values when the browser exposes them.

## Camera background effects

The optional `background-effects.mjs` module supports portrait blur and
background replacement. The browser separates the foreground and sends the
composited camera track through the existing call. The local call preview
uses that same track. The chat app can supply a `File` from an image picker,
a `Blob`, or an image URL that permits fetch from the chat origin.

```js
import { createBackgroundProcessor, supportsBackgroundEffects } from "/sdk/v1/background-effects.mjs";

const cameraBackground = {
  available: supportsBackgroundEffects(),
  blur: () => room.setCameraProcessor(createBackgroundProcessor({ mode: "blur" })),
  image: file => room.setCameraProcessor(createBackgroundProcessor({ mode: "image", image: file })),
  off: () => room.setCameraProcessor(null),
};
```

Use `join({ callId, cameraProcessor, ... })` to choose an effect before the
first camera frame is published. Set the processor while the camera is off
to apply it on the next enable. The selected processor survives camera
switches, toggles, and transport reconnects. On a failed change the
previous feed is preserved when it is still available. If a running
processor fails, the room turns the camera off and emits an `error` event.
Display these failures in the host UI. Screen and microphone use their own
tracks.

The native server serves the module and the adjacent `effects/` directory
under `/sdk/v1/`. When copying SDK assets to the chat frontend, copy
`background-effects.mjs`, `background-effects.d.mts` for TypeScript, and
`effects/{tf.mjs,model.json,group1-shard1of1.bin,LICENSE.txt}` as a matched
set. The same assets are available in `dist/site/assets/` after `npm run site`.
Use `assetsUrl` on the processor options if you host the runtime files
elsewhere. The browser must be able to load the runtime module and fetch
the model and weights, subject to your CSP and any cross-origin headers.
Load errors can still occur after the feature check. The module loads the
model and runtime on first use and processes video in the browser at up to
15 frames per second, bounded to 960×540 for landscape or 540×960 for
portrait. Test device performance and output quality before enabling effects
for your users.

### Custom processors

A `CameraProcessor` receives `(input, { signal, onError })` and returns
a live, distinct video `MediaStreamTrack` or a promise for one. Start
producing frames before returning. The room owns the input and output
tracks. Observe the abort signal during setup and release any processor
resources when it aborts, including frame callbacks, model state, and
detached video elements. Report runtime failures through `onError(error)`.
The SDK may prepare a new pipeline while the current one is still running.

## Events

| Event | Detail |
| --- | --- |
| `participants` | Read the current `room.participants` map after the event. |
| `participant-joined`, `participant-updated`, `participant-left` | Participant ID, audio, camera, screen and connected flags |
| `track` | MID, kind, participant ID and the receiver track. A vacant slot has a null participant ID. |
| `tracks-cleared` | Discard old receiver tracks when a transport is rebuilt. |
| `local-track`, `devices` | Local publication or media-device list changed. |
| `speaker`, `screen` | Active speaker ID or null, or Boolean local sharing state |
| `status` | Connecting, connected, reconnecting, failed, or left |
| `generation` | A recovery moved the call to a new room generation. |
| `error`, `capability` | Actionable failure or a browser capability fallback |

Call `room.diagnostics()` only when the user requests diagnostic collection.
The returned object includes connection time, reconnect count, ICE state,
candidate classes and relay protocol where exposed, RTT, packet counts,
jitter, decoded frames, and dimensions. It omits SDP, raw candidates,
addresses, identities, tokens and media. The demo exports it locally.
A relay candidate pair confirms TURN was selected. A failure before candidate
selection can have several causes, including a denied microphone or camera,
blocked media traffic, missing TURN fallback, or a server capacity error.
