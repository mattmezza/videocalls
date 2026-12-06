# Control API

Use an HTTPS backend-to-backend connection. Send
`Authorization: Bearer <apiKey>`. The control secret grants operator access
to rooms, node selection, and all media permissions. Never put it in browser
code. Error responses are JSON objects with an `error` code.

| Method and path | Result |
| --- | --- |
| `POST /v1/rooms` | Reserve a node for `{id, expectedParticipants: 10, region?, nodeHint?}`. The public room ID makes exact retries idempotent. |
| `GET /v1/rooms/{id}` | Node ID, generation, reserved participant count and room state |
| `PATCH /v1/rooms/{id}` | Update `expectedParticipants` and reassess placement before activation. The new generation invalidates prior credentials. |
| `DELETE /v1/rooms/{id}` | Mark a room ended, release its reserved capacity, and disconnect participants. |
| `POST /v1/rooms/{id}/join-credentials` | Issue scoped short-lived browser credentials. |
| `GET /v1/rooms/{id}/participants` | Current local participants, or the latest remote node snapshot |
| `DELETE /v1/rooms/{id}/participants/{participantId}` | Revoke admission and remove a participant. The ban lasts until the room is ended. |
| `POST /v1/rooms/{id}/recover` | Move a room to a different healthy node with `{operationId, generation}`. The public ID is preserved. |
| `GET /v1/nodes` | Profile, region, health, drain state, and media usage for each registered node |
| `POST /v1/nodes` | Register a temporary media node or set its `draining` flag with the operator API key. Use the node fields from `deploy/control.json`. |
| `POST /v1/nodes/heartbeat` | Node-authenticated health, traffic measurements and snapshots |
| `POST /v1/nodes/admit` | Node-authenticated authoritative check for a new split-deployment connection |
| `GET /healthz`, `GET /readyz`, `GET /metrics` | Process health, ability to accept new work, and bounded-cardinality metrics. Metrics require the API or node heartbeat key outside the loopback demo. |

Identifiers are 1–64 ASCII letters, digits, underscores, or hyphens.
Create returns 201 for the first reservation, 200 for an exact retry, 409
for conflicting options, or 503 `capacity_unavailable` if budgets cannot
serve it. A reservation expires after 15 minutes without a join. Admission
reassesses it at that point. Active rooms stay on the assigned node until
ended or recovered. Repeat recovery with the same operation ID. A stale
room generation yields 409. During a node failure the chat app can offer
the host a recovery action, then have participants reconnect with new
credentials. Existing SCTP data, browser capture grants, and live media
paths do not move with the room.

Set `allowProvisioning` to `true` on room creation to accept a waiting room
when capacity is unavailable. The first response is 202 and the controller
emits `room.waiting`. The provisioner can start a server in a configured
profile and region, register it via `POST /v1/nodes`, and wait for its
authenticated ready heartbeat. A subsequent join-credentials request
retries placement. Until then it returns 503 `room_waiting` during the
reservation window. Set `draining` to `true` on the node to stop new room
placement and wait for the active rooms to finish before shutting it down.
Repeat node registration after a control restart. Registration conflicts
return 409 if the same ID is used with different node settings or keys.

## Join credentials

```sh
curl -fsS 'https://calls.example.com:8443/v1/rooms/team-sync/join-credentials' \
  -H "Authorization: Bearer $VIDEOCALLS_API_KEY" \
  -H 'Content-Type: application/json' \
  --data '{"participantId":"alex","permissions":7}'
```

Permissions are bits 1 for audio, 2 for camera, 4 for screen, and 8 for a
reserved moderation scope. Invoke moderation through the trusted control
API. The output includes `signalingUrl`, `token`, `generation`, and
`iceServers` in browser format. Request fresh credentials for a reconnect.
A new session for the same participant supersedes its existing session.
Join lifetime is 75 seconds. TURN credentials use a separate secret and
expire after 12 hours.

## Lifecycle webhooks

Configure `webhookUrl` and `webhookSecret` on the control instance. The
SQLite outbox sends HTTPS POSTs with `X-Videocalls-Event` and
`X-Videocalls-Signature: sha256=<hex>`. Verify HMAC-SHA256 over the ASCII
event ID, a dot, and the original body bytes. Deduplicate using the event
ID and sender database identity. Return 2xx only when the event can be
considered delivered. Other responses are retried with bounded exponential
backoff. The queue is capped at 10,000 events. Restore a database
and webhook deduplication state together if you rely on delivery history.

Events cover waiting for capacity, room creation, activation, reassignment,
ending, and participant
join/leave on the colocated media node. Split deployments use authenticated
participant snapshots. Snapshot delivery and freshness depend on the
heartbeat path.
