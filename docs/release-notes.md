# Release notes

## 0.3.0

Download the browser SDK archive or the Android Maven repository archive from
the [GitHub release](https://github.com/mattmezza/videocalls/releases/tag/v0.3.0).

- The browser SDK uses WebGL 2 for person segmentation, standard and portrait
  blur, and background images on supported hardware. CPU processing is available
  automatically if the GPU renderer cannot start.
- The native Android SDK provides on-device GPU blur for the preview and the
  outgoing camera track. It also includes voice, camera controls, screen sharing,
  and media lifecycle fixes.
- The [chat integration guide](chat-integration.md) covers loading the browser
  assets, and the [Android SDK guide](../sdk/android/README.md#use-the-release)
  describes the Gradle dependency.

## 0.2.0

The [GitHub release](https://github.com/mattmezza/videocalls/releases/tag/v0.2.0)
includes static Linux amd64 and arm64 binaries, SHA-256 checksums, dependency
notices, and a multi-platform [GHCR image](deployment.md#oci).

- Optional browser-side portrait blur and background images, with a camera
  processor API and controls in both demos.
- Camera effects use a worker with SIMD inference, adaptive person masks,
  and up to 30 fps output for smoother portrait blur and background images.
- A [chat integration guide](chat-integration.md) for developers and coding agents.

## 0.1.0

The [GitHub release](https://github.com/mattmezza/videocalls/releases/tag/v0.1.0)
includes static Linux amd64 and arm64 binaries, SHA-256 checksums, and
dependency notices. See the [container installation guide](deployment.md#oci)
for the multi-platform image.

- One C17 Linux executable embeds the HTTPS/WSS service, an Opus/VP8 SFU,
  a quota-limited coturn worker, plain JavaScript SDK, and browser demo.
- Calls support device selection, microphone mute, camera visibility and
  pins, a ten-track audio stage, and a single active screen presenter.
- One-host SQLite and split node deployments share a versioned control API,
  scoped joins, deterministic reservations, draining, and disruptive
  host-initiated room recovery.
- The repository includes a scratch OCI build, systemd unit, installer,
  dependency inventory, and deployment examples.

See the [validation report](validation.md) for measured workloads,
interop results and outstanding validation.
