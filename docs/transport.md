# Transport and security

```mermaid
flowchart LR
  Chat["Chat backend"] -->|"HTTPS control"| Control["Control + SQLite"]
  Browser["Browser SDK"] -->|"WSS signaling"| SFU["Media SFU"]
  Browser <-->|"ICE / DTLS-SRTP"| SFU
  Browser <-->|"TURN/UDP or TURN/TLS"| Relay["Embedded TURN worker"]
  Relay <-->|"Relayed DTLS-SRTP"| SFU
  SFU -->|"Authenticated admission + heartbeats"| Control
```

The chat service owns identity and access to a channel. The control
service owns placement and admission. A media node owns its transient
peer, RTP, and subscription state. In split deployments an established call
keeps its media paths during a control outage. New split admissions depend
on an authoritative control check.

## Signaling v1

Open `/v1/signal` with the configured browser Origin. Send a text JSON
`{type:"join",token}` as the first frame. On `joined`, the browser sends an
Opus/VP8 BUNDLE offer. The server replies with `answer`, one server
`candidate`, and `end-candidates`. The SFU is ICE Lite and learns the
remote address from authenticated connectivity checks. It accepts the
browser's trickled candidate messages for protocol symmetry.

The media layout is fixed for a connection. In order, it contains
microphone, camera, and screen send slots, then ten audio receive slots,
ten camera receive slots, and one screen receive slot. Firefox uses
bundle-only media sections in its offer. Slot MIDs and outgoing SSRCs
persist across subscription changes. A `subscription` event maps a MID to
a participant and kind. Send `visibility` with a capped list of tiles and
a `hidden` flag, `publish-state` for microphone and camera, and `screen`
with an `acquire`, `renew`, or `release` action. A screen lease lasts 15
seconds and refreshes every four seconds while the presenter is sharing.

The SDK serializes signaling and uses `replaceTrack` for capture changes.
On connection failure it fetches fresh credentials and constructs a fresh
peer connection. In-place ICE restart is a remaining interoperability
feature. Reconnecting the same identity replaces the previous server peer.

## Packet forwarding

The SFU authenticates incoming packets, identifies a publication by SSRC
and negotiated MID/RID, and does per-subscriber RTP sequence, timestamp and
payload type translation. It preserves VP8 frame starts when changing sources
or layers. It sends RTCP sender reports to viewers and receiver reports to
publishers, requests PLI keyframes, retransmits a bounded cache on Generic
NACK, and uses receiver-report loss and a
per-receiver token bucket to reduce camera demand. Audio and screen traffic
bypass the camera token bucket. The server selects at most one camera
encoding per participant and viewer. The initial three encoder targets
are 150, 350 and 650 kbps. An unsupported sender can retain a single
layer. Audio is capped at ten remote tracks per listener. At larger room
sizes the SFU selects an audio stage using smoothed RTP audio levels.

The current feedback fallback uses report loss, without negotiated
transport-wide feedback or RTX. Observable ingress and egress count
authenticated SRTP/SRTCP payload and headers at the media socket; UDP/IP
and TURN tunnel overhead require independent measurement. The media
reactor allocates packet buffers through libre on receive and reuses the
outgoing scratch buffer for each subscriber. Per-subscriber video caches
are bounded. The control role owns synchronous SQLite operations in split
deployments. Colocated API and media share a reactor, so storage latency
can affect small one-box calls.

## Trust boundary

The authenticated signaling channel carries the expected SHA-256
fingerprint. An ICE check must authenticate with the peer's local ICE
password before the SFU accepts DTLS. The SFU checks the presented client
certificate fingerprint after the handshake. OpenSSL provides TLS and
DTLS plus SRTP key export. libSRTP handles SRTP/SRTCP authentication,
replay checks, and protection. The SFU's processes and host can see
decrypted media while forwarding packets. The relay transports encrypted
media between endpoints, even when it terminates TURN/TLS.

Use independent API, node signing, heartbeat, webhook, and TURN secrets.
Node tokens bind the room, node ID, participant ID, publishing bitmask,
generation, cap and expiration. The server's token format has one fixed
HMAC-SHA256 algorithm. Use HTTPS/WSS with valid certificates in production.
Use a narrow Origin and relay peer allowlist. The demo binds only to local
loopback and issues open local credentials for testing.

The design follows the browser media transport and TURN behavior described
by [RFC 3550](https://www.rfc-editor.org/rfc/rfc3550.html#section-6.4),
[RFC 8825](https://www.rfc-editor.org/info/rfc8825/),
[RFC 8834](https://www.rfc-editor.org/rfc/rfc8834), and
[RFC 8656](https://www.rfc-editor.org/rfc/rfc8656). LiveKit informs
[selective subscriptions](https://docs.livekit.io/transport/media/subscribe/),
[layer demand](https://docs.livekit.io/transport/media/advanced/), and
[draining](https://docs.livekit.io/transport/self-hosting/distributed/).
