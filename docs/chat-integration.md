# Integrate Videocalls into a chat app

Give this guide to the coding agent working in your chat app's repository.
Start with this prompt and attach a link to this page.

> Integrate Videocalls into this chat app following the chat integration
> guide. Reuse the app's authentication, channel permissions, backend routes,
> UI conventions, and tests. Implement call creation, joining, leaving, and
> host moderation end to end. Verify with two independently authenticated
> users and a user outside the channel. Report the configuration and files
> needed to run it locally and deploy it. Include optional camera effects
> if the app uses a compatible Videocalls SDK.

## Inspect the host app

- Find how the app authenticates requests, scopes tenants and channels,
  checks membership and moderator roles, and publishes live changes to chats.
- Identify the channel header or call surface, where it mounts and unmounts,
  and how the app already tests multi-user behavior.
- Confirm the target Videocalls version and deployment URLs. Use the
  [control API](api.md), [SDK reference](sdk.md), and
  [deployment guide](deployment.md) for the version you deploy. The core call
  flow works with v0.1.0. Use the v0.3.0 SDK for GPU camera effects. Download
  both SDK archives from the [v0.3.0 release](https://github.com/mattmezza/videocalls/releases/tag/v0.3.0).

## Configure the two services

Run Videocalls as a separate service. For local media testing, the
[embedded demo](../demo/) and [local quickstart](https://matteo.merola.co/videocalls/docs/#local-quickstart)
provide a working starting point. To test the actual integration, point
the chat backend at the local control API and set Videocalls' `origin` to
the chat browser page's exact scheme, host, and port. Use the loopback
development config only for local testing. For production use HTTPS, WSS,
and externally reachable media and TURN endpoints.

| Setting in the chat app | Scope |
| --- | --- |
| Videocalls control base URL | Chat backend. Use the deployment's authenticated HTTPS API. |
| Videocalls control API key | Chat backend secret store. Send as a Bearer token on control requests. |
| SDK assets | Chat frontend. Use the installed binary's `/sdk/v1/` or extract the browser SDK archive into the chat frontend's public assets. |

The browser needs the exact WSS URL returned by admission. If the chat
uses a Content Security Policy, allow the SDK assets and signaling host.
If the call is embedded in an iframe, configure the camera, microphone,
and display-capture permissions policy for the host and frame. The
[transport guide](transport.md) describes what the media service can access.

## Implement backend routes

Choose route names that match the chat app. Here is a minimal route map.
Authenticate every route and scope its channel and call lookup to the
request's tenant and authenticated user.

| Chat backend route | Check and action |
| --- | --- |
| `POST /api/channels/{channelId}/calls` | Check membership and call creation permission. Allocate a unique Videocalls room ID, persist the channel–call association, and reserve the room via `POST /v1/rooms`. Broadcast the active call through the app's own chat events. |
| `POST /api/calls/{callId}/join` | Resolve the call's channel and recheck current membership. Request `POST /v1/rooms/{id}/join-credentials` with a stable participant ID derived from the authenticated identity and permissions derived on the backend. Return the credential response with `Cache-Control: no-store`. |
| `DELETE /api/calls/{callId}` | Check the app's host or moderator authority. End the room via `DELETE /v1/rooms/{id}` and clear the active call in chat. |
| `DELETE /api/calls/{callId}/participants/{participantId}` | Check moderator authority and the target's room association, then forward to the matching control route. |

Use a new room ID for each call session, including a later call in the same
channel. Videocalls room and participant IDs accept 1–64 ASCII letters,
digits, underscores, or hyphens. If your own IDs differ, persist a stable
mapping. Serialize concurrent starts for the same channel when your product
allows only one active call. Keep a pending call ID across retries so an
upstream timeout can be retried with the same ID and create options. Only
publish the new call as joinable once reservation succeeds.

The upstream create body is `{ id, expectedParticipants: 10 }`. The join
body is `{ participantId, permissions }`. Bits 1, 2 and 4 grant microphone,
camera and screen share respectively. For example, a listener has permission
0 and a member allowed to publish all three has permission 7. Keep participant
identity and permission selection on the backend. Return `signalingUrl`,
`token`, `iceServers`, and `generation` to the SDK. Mint credentials for
every join request, including reconnects. Do not persist or log tokens, TURN
passwords, or other credentials.

Carry host-safe error codes through your routes so the frontend can handle
ended rooms, a call waiting for capacity, and unavailable media. When a
user's channel access is revoked during a live call, deny further joins and
use upstream participant removal to terminate their active media session.
Use the chat app's existing CSRF protection if these routes use cookies.

## Wire the browser call surface

Place the join action behind a user click. This example uses the bundled UI.
Replace the URLs, authentication headers, and state handling with your app's
conventions. Add an element with ID `call` and load `/sdk/v1/call.css` when
using `mount()`.

```js
import { createVideocalls } from "/sdk/v1/videocalls.mjs";

const calls = createVideocalls({
  async getJoinCredentials({ callId, signal }) {
    const response = await fetch(`/api/calls/${encodeURIComponent(callId)}/join`, {
      method: "POST",
      credentials: "same-origin",
      signal,
    });
    if (!response.ok) {
      const result = await response.json().catch(() => ({}));
      throw Object.assign(new Error("Could not join the call"), { code: result.error });
    }
    return response.json();
  }
});

async function openCall(callId, viewSignal) {
  const panel = document.querySelector("#call");
  const room = await calls.join({ callId, microphone: true, camera: false });
  if (viewSignal.aborted) {
    room.leave();
    return;
  }
  const unmount = calls.mount(panel, { room });
  function close() {
    viewSignal.removeEventListener("abort", close);
    room.removeEventListener("status", onStatus);
    unmount();
    room.leave();
  }
  function onStatus() {
    if (room.status === "left") close();
  }
  room.addEventListener("status", onStatus);
  viewSignal.addEventListener("abort", close, { once: true });
  return { room, close };
}
```

In your UI, disable duplicate joins while a join is pending. Abort the
call view when it closes or changes channels, and show permission errors
and reconnect states. Joining from a second tab with the same participant
ID supersedes the first tab. Leaving a tab releases its local tracks
without ending the room for everyone.

With a custom UI, render `room.localStream` in a muted, inline video element.
Map remote audio, camera and screen streams using `room.subscriptions`,
`room.remoteTracks`, and the `track` event. A null participant clears a
subscription and `tracks-cleared` invalidates old tracks on reconnect.
Initialize the UI from the maps after join and listen for subsequent
events. Report visible camera tiles with `setVisibleTiles()`, including
pin priority and page visibility. Call `startScreenShare()` from a user
gesture and account for the browser's autoplay policy when playing audio.
Use the [SDK reference](sdk.md) for the full events and methods.

For compatible SDK builds, add Off, Blur and Image controls to the chat
app's own UI and apply them with `room.setCameraProcessor()`. Refer to
[camera effects](sdk.md#camera-background-effects) for the module, asset
paths, and example. Store preferences in the chat app if desired. Keep
local image selection client-side unless the app explicitly offers synced
backgrounds.

## Handle call state and recovery

Use the chat app's own active-call record to show the call to channel
members. If you consume Videocalls lifecycle events to reconcile that
record, verify the webhook HMAC over the raw body and deduplicate
retries before updating state. The [webhook contract](api.md#lifecycle-webhooks)
covers signatures and delivery. Call recovery is an authorized backend
action using the documented operation ID and generation. On recovery,
the browser requests fresh admission for the same call ID and a
presenter may need to start sharing again.

## Verify the integration

- Two members can start and join the same call, hear each other, show camera
  video, switch devices, share a screen, and leave. Verify video and audio
  actually arrive on the other client.
- Signed-out callers and users outside the channel cannot obtain join
  credentials or mutate the call. Regular members cannot end the call or
  evict another participant unless the app grants them that role.
- Concurrent create requests and retries reuse the intended call. Leaving
  one client preserves the call for the other. Ending the call closes it for
  everyone, and a subsequent call in that channel receives a different ID.
- Disconnect and reconnect a member. Verify fresh credentials are requested,
  the same participant identity is reused, and media resumes. Test any
  enabled TURN path from a real client outside the server's network.
- If effects are enabled, verify the remote video shows blur and a custom
  image, the effect survives a camera switch and reconnect, and camera
  shutdown releases capture. Check the app's supported desktop and mobile
  browsers and capture-denied states.
- Run the host app's existing test suite and add coverage where these
  integration paths are otherwise untested. Document the exact local
  startup steps, environment variables, and any browser or network cases
  that could not be verified.
