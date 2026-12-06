# Validation and capacity

This report describes preview tests. Operator profiles are capacity
hypotheses until tested on the intended hardware and network path.

| Test | Result |
| --- | --- |
| Chromium 141.0.7390.37 on Linux x86-64 | Opus/VP8 direct UDP, forced TURN/UDP and forced TURN/TLS. The direct test decoded a synthetic 1080p presentation, rejected a second presenter, changed subscriptions, muted, and reconnected after signaling loss. |
| Firefox 142.0.1 on Linux x86-64 | Direct Opus/VP8, BUNDLE-only SDP, synthetic screen, mute, subscriptions, and reconnect. The local fixture binds media to a non-loopback IPv4 address for Firefox. |
| Safari and mobile devices | Pending. Playwright WebKit on Linux cannot establish actual macOS or iOS Safari support. |
| HTTPS and placement | Verified HTTPS, signed credential issuance, authorization, node heartbeat, 24 concurrent create retries, drain, large-profile selection, disrupted recovery with stable call ID and denial of the old generation. |
| ARM64 | The CI matrix builds the static executable and runs integration tests on a native Linux arm64 runner. |
| Local 10-person call | Ten browser publishers, up to nine remote cameras per viewer, 1080p synthetic screen, same Linux host as generator. See the local measurements below. |
| Actual 100 publishers, divergent selections and churn | Unmeasured. The server enforces ten camera slots and a ten-track audio stage. |
| 200 Mbps Contabo, constrained or lossy network, large calls and LiveKit comparison | Unmeasured. No corresponding deployment or matched benchmark host was used. |

Chromium and Firefox used one BUNDLE peer connection, RTCP mux, DTLS 1.2
and `SRTP_AES128_CM_SHA1_80`. The offered extensions used by the SFU are
MID, RID and RTP audio level when present. RTCP fallback includes receiver
reports, PLI and Generic NACK. H.264, temporal SVC, RTX, TWCC, Safari
behavior and device-specific screen audio remain outside this support
claim.

## Local 10-person smoke measurement

Arch Linux x86-64, kernel 7.2.11, Intel Core Ultra 5 235U, 14 logical CPUs.
The service was pinned to logical CPU 2 with `taskset`. Chromium
141.0.7390.37 ran on the same host. The first run used the native development
binary, loopback UDP, ten synthetic audio/camera publishers and a synthetic
1080p screen share, with a 12-second steady-state interval and 0% TURN.
Startup took 86 ms, p50/p95 transport join took 252/340 ms, and initial
decoded media after layout assignment took 188/222 ms. Sampled peak
process-tree RSS was 16,176 KiB. The sampled run used 0.93 CPU seconds across
15.2 seconds. A real 1-vCPU VPS and cgroup peak were not measured in this
run. The figures are a local functional measurement.

```sh
make test
make browser
VC_BROWSER=firefox make browser
VC_CPU=2 VC_CLIENTS=10 VC_DURATION=30 make benchmark
```

The benchmark emits raw per-second counters, setup times, and redacted
browser reports as JSON. The steady-state workload fixture uses
deterministic audio, moving cameras and scrolling-size text on a
1920×1080 synthetic screen. `VC_RELAY=udp` or `VC_RELAY=tls` forces relay.
Use a dedicated load generator for capacity qualification. The supplied
LiveKit [benchmark reference](https://docs.livekit.io/transport/self-hosting/benchmark/)
describes the comparison workload and runner. Match bitrate, codecs, visible
layers, hardware, network path, relay share, and security settings before
comparing results.

100 viewers × 10 cameras × 150 kbps is 150 Mbps of video payload.
A 2 Mbps presentation multiplied across 100 viewers adds 200 Mbps.
That is 350 Mbps before audio, IP, crypto, or relay overhead. The
illustrative 200 Mbps host cannot carry that demand.

## Release gates

A production release needs a clean static artifact, direct and relay
media tests, actual desktop Safari and mobile validation, and measured
capacity on the minimum supported topology. The automated release
workflow exercises integration and Chromium direct/UDP/TLS relay paths on
the release binary. Safari, separate-host load, real UDP-blocked network
and Contabo-class measurements must be recorded before claiming that
release envelope. Firmware, browser and kernel combinations outside the
test matrix require separate validation.

The installer and GitHub release workflow are wired. The repository is a
preview until the outstanding manual and capacity gates are satisfied.
