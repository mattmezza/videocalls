# Validation and capacity

The supported workload below describes a preview. The sample placement
profiles are starting budgets that operators must size for their hardware
and network path.

## Browser and service checks

| Check | Observed behavior |
| --- | --- |
| Chromium 141.0.7390.37 on Linux x86-64 | Opus/VP8 through direct UDP, forced TURN/UDP, and forced TURN/TLS. Direct media tests exercise a synthetic 1920×1080 screen, single presenter enforcement, hidden camera opt-out, mute, and reconnect after signaling loss. |
| Firefox 142.0.1 on Linux x86-64 | Direct Opus/VP8 with BUNDLE-only SDP, synthetic screen, visibility, mute, and reconnect. The local Firefox fixture advertises a non-loopback IPv4 address. |
| Playwright WebKit 26.0 on Linux x86-64 | Direct Opus/VP8, synthetic screen, presenter lease, visibility, mute, and reconnect in the Playwright Noble container. |
| macOS Safari, iOS and Android | Actual device checks are pending. The browser harness uses synthetic tracks in place of the platform capture picker. |
| HTTPS, placement and lifecycle | Verified HTTPS, scoped credentials, authenticated webhooks with retry, provisioning and heartbeats, 24 concurrent idempotent creation requests, draining, selection of the large profile, and explicit recovery between two media processes with the same public call ID and an invalidated old generation. |
| Control outage | In a split deployment, both Chromium peers stayed connected and each received over 120 more audio packets in 2.5 seconds after the control process exited. |
| Relay-only process | The same executable, running with `--role turn`, answered a STUN Binding request and shut down on SIGTERM. |
| Compact embed | Chromium rendered remote video and toggled the camera pin in a 400 CSS pixel viewport. |
| Static Linux amd64 and arm64 | Native CI runners exercise both builds and check the ELF interpreter and runtime dependency tables. The release workflow also runs Chromium relay tests on Linux amd64. |

The tested transport uses one BUNDLE peer connection, RTCP mux, DTLS 1.2,
and `SRTP_AES128_CM_SHA1_80`. The SFU negotiates MID, RID, and RTP audio
level when offered. Video feedback uses receiver-report loss, PLI, and
Generic NACK. Transport-wide congestion control, RTX, H.264, in-place ICE
restart, and screen-source audio remain open. Reconnection builds a fresh
peer connection with a fresh join credential. See the [transport guide](transport.md).

## Running the measurements

```sh
make test
npm ci
npx playwright install chromium firefox
make browser
VC_BROWSER=firefox make browser
sh scripts/oci-static.sh 0.1.0-dev amd64
sh tests/network.sh meeting
sh tests/network.sh livekit
VC_DURATION=12 sh tests/network.sh loss
VC_DURATION=12 sh tests/network.sh limited
sh tests/network.sh blocked
VC_CLIENTS=24 VC_CHURN=1 VC_DURATION=10 sh tests/network.sh meeting
```

The fixture produces continuous synthetic audio, moving cameras, and a
1920×1080 screen with changing text. Both implementations use browser
Opus/VP8 over DTLS-SRTP, three nominal camera bitrate ceilings of
150/350/650 kbps, and a 2 Mbps screen ceiling. Realized media bitrates
and layer selection depend on each implementation and browser feedback.
Each browser publishes, pins a different camera, and rotates its visible
set. Above 11 participants, viewers have different selected camera sets.
The optional churn scenario disconnects and rejoins one publisher.

The network script uses Docker on Linux with isolated server and browser
network namespaces, cgroup quotas and an ephemeral test certificate.
It writes browser stats and media counters as JSON. Server cgroup memory,
CPU time, network I/O and sampled process RSS go to stderr. The loss case
shapes browser outbound traffic with 55 ms delay, 12 ms jitter, 1% loss,
and 3% reordering with 25% correlation. The limited case applies a 4 Mbps
aggregate UDP downlink policer after all viewers have decoded the layout,
then samples the call again eight seconds after removing the policer.
The blocked case drops client UDP apart from DNS and leaves direct ICE
selection enabled. The LiveKit
comparison uses the pinned [v1.13.11 server](https://github.com/livekit/livekit/releases/tag/v1.13.11)
and JS client 2.26.2 with dynacast. Its HTTPS/WSS test proxy runs outside
its server cgroup and adds a signaling hop.

To run a load generator on a separate host, invoke `node tests/benchmark.mjs`
with `VC_BASE_URL` set to an HTTPS staging node and `VC_API_KEY` set to an
operator key for that isolated deployment. Use a dedicated room and enough
accounted generator CPU and RAM for the number of browser publishers. The
harness supports up to 100 browsers. With a shared Linux host, the server
and generator still compete for physical resources even in separate
containers. The comparison methodology follows LiveKit's
[benchmark reference](https://docs.livekit.io/transport/self-hosting/benchmark/).

## Local measurements

All measurements used an Intel Core Ultra 5 235U with 14 logical CPUs,
Arch Linux 7.2.11-arch1-1, and Chromium 141.0.7390.37 on x86-64. The
separate-container scenarios used a Docker bridge on the same physical
host. The videocalls static artifact was 10,138,416 bytes.

The loopback development build pinned to one logical CPU reached readiness
in 57 ms and used 12,176 KiB RSS before joins. Ten browsers ran for 30
seconds with the share, and all nine viewers decoded the full camera
layout alongside the screen at the checkpoint. The peak sampled RSS was
19,112 KiB. It used 1.69 CPU seconds over the 35-second sampled interval.
Transport setup was 191/268 ms p50/p95, and first decoded media after
layout was 655/721 ms. The sample ended with 5,415,997 B ingress and
36,279,542 B egress at the SFU, zero overload drops, and no relayed
clients. The fixture disabled TURN for this run. [Raw data](measurements/native-loopback-10.json).

### Ten publishers and one screen on a one-vCPU quota

Each server container had a one-vCPU quota and a 250 MiB memory limit.
Videocalls ran HTTPS/WSS, SQLite, the SFU and its coturn worker. LiveKit ran
its server with local signaling and RTP over UDP. Both runs used direct
ICE, so zero measured endpoints selected TURN. The ten browsers published,
selected nine remote cameras, and forwarded one 1080p screen for 20 seconds.
All nine audience members decoded the screen and nine cameras at the
steady-state checkpoint in both runs.

| Measurement | videocalls | LiveKit v1.13.11 |
| --- | ---: | ---: |
| Peak cgroup memory | 16.1 MiB | 145.1 MiB |
| Peak sampled process-tree RSS | 22,960 KiB | 186,884 KiB |
| Container CPU time | 2.075 s | 8.885 s |
| CPU periods throttled | 0 of 255 | 11 of 280 |
| Container network ingress | 5.04 MB | 39.9 MB |
| Container network egress | 30.3 MB | 23.3 MB |
| Setup time p50/p95 | 221/268 ms | 528/657 ms |
| First decoded media after layout p50/p95 | 181/207 ms | 233/360 ms |

Videocalls' media counters reported 3,720,200 B received and 24,429,229 B
sent, with 17,758 ingress packets, 116,767 egress packets, and zero
overload drops. LiveKit reported 30,398,118 B incoming and 16,987,261 B
outgoing as initial packets. The measurements use each implementation's
own packet counters. Container I/O includes signaling and network overhead.
Observed camera layers differed. Videocalls decoded 81 thumbnails and nine
720p cameras at the final snapshot. LiveKit decoded 90 thumbnails. Its
setup timer includes initial publication and its test proxy adds a hop.
The figures characterize these runs. A throughput comparison requires
equal realized media bitrates, layers, and network paths.
[Videocalls samples](measurements/container-meeting-10.json)
and [LiveKit samples](measurements/container-livekit-10.json).

The static executable with the TURN worker held 13,720 KiB combined RSS
at six idle samples over 20 seconds. The CPU counters showed no ticks at
10 ms resolution. In a 90-second repeat of the one-vCPU meeting, all
nine viewers decoded nine remote cameras and the 1080p share at the final
checkpoint. The service peaked at 16.3 MiB of cgroup memory, used 7.993
CPU seconds, and recorded zero overload drops. After clients closed,
container memory returned to 5.3 MiB. Docker reported 36.9 MB ingress
and 137 MB egress. These tests cover short idle and active intervals.
[Idle samples](measurements/idle-static.json) and [90-second samples](measurements/container-soak-10.json).

### Churn and constrained links

- **24 publishers.** All viewers initially decoded ten cameras. All 24
  changed camera selections, none exceeded the cap, and one publisher
  explicitly left and rejoined. At the steady-state checkpoint, 10 of 23
  viewers decoded the screen alongside all ten cameras. At the final
  checkpoint, 21 of 24 viewers had ten assigned camera subscriptions.
  Peak cgroup memory was 29.0 MiB, sampled peak RSS was 38,004 KiB, and the
  service used 4.010 CPU seconds. Docker reported 10.5 MB ingress and
  57.2 MB egress. [Raw data](measurements/container-churn-24.json).
- **Delay, jitter, loss and reordering.** Ten publishers joined with a
  p50/p95 setup time of 1,050/1,269 ms. Every viewer had at most four camera
  subscriptions at the final checkpoint, and the full layout with screen
  was unavailable at the steady-state checkpoint. The SFU recorded 216
  overload drops and 216 keyframe requests. Docker reported 5.87 MB
  ingress and 20.7 MB egress. [Raw data](measurements/container-loss-10.json).
- **4 Mbps shared downlink.** All 90 remote audio tracks appeared in the
  browser counters during the 12-second limit, with about 36% interval
  packet loss across those tracks. The 1080p screen had decoded in all
  receivers before the two-second baseline snapshot, was absent at that
  snapshot and under the limit, and decoded alongside all nine cameras
  in all receivers eight seconds after the limit was removed. Audio
  intelligibility remains unmeasured. [Raw data](measurements/container-limited-10.json).
- **Client UDP blocked.** Both Chromium endpoints selected TURN/TLS with
  no forced ICE policy and decoded two-way audio and camera video. The
  colocated service tree reached 7.9 MiB cgroup memory and used 0.174 CPU
  seconds. Docker reported 107 kB ingress and 134 kB egress. The counters
  include API and SFU traffic alongside the relay. [Raw data](measurements/container-blocked-2.json).

100 viewers × 10 cameras × 150 kbps is 150 Mbps of camera payload. A 2 Mbps
screen sent to 100 viewers is another 200 Mbps. The 350 Mbps total excludes
audio, packet and crypto overhead, and relay traffic. A 200 Mbps link
requires a smaller layout or lower rates for that scenario.

## Release gates

The [v0.1.0 preview](https://github.com/mattmezza/videocalls/releases/tag/v0.1.0)
is available as a GitHub prerelease.
Actual desktop Safari and iOS/Android validation, separate-machine capacity
loads, 100 publishing participants with churn, and a representative 200 Mbps
Contabo-class deployment are pending. An external restrictive-network run,
long-duration resource testing, and measurements of video recovery under
limited downlink on independent network paths are also pending. The current
results cover preview workloads and simulated network conditions.
