<picture>
  <img src="docs/banner.webp" alt="Videocalls · Self-hosted video calls">
</picture>

# videocalls

Self-hosted voice, video, and screen sharing for chat apps. Your chat backend
authenticates users, checks channel membership, and decides who may publish.
Videocalls assigns the call to a media node and forwards the tracks each
browser is watching.

[Documentation](https://matteo.merola.co/videocalls/docs/) ·
[Browser demo](https://matteo.merola.co/videocalls/demo/)

Build from source or install the
[v0.3.0 release](https://github.com/mattmezza/videocalls/releases/tag/v0.3.0)
on Linux amd64 or arm64. The release also includes browser and Android SDK archives.
Chromium, Firefox and Playwright WebKit on Linux passed direct call tests.
Chromium also passed TURN/UDP, TURN/TLS and UDP-blocked fallback through
the embedded relay. The [validation report](docs/validation.md) records
the workloads, measurements and remaining release gates.

- C17 server with HTTPS/WSS, a packet-forwarding SFU, and an optional TURN worker launched by the same executable.
- Plain JavaScript SDK with a headless API, a compact mountable interface, and TypeScript declarations.
- [Native Android SDK](sdk/android/README.md) for voice, video, and screen sharing.
- One-host operation with SQLite, plus separate control, media, and relay roles.
- Opus audio, VP8 camera simulcast, selective camera forwarding, and one shared screen per room.

## Run a local call

Install a C/C++ build toolchain, CMake 3.22 or later, Python 3, OpenSSL 3
development headers, curl, and unzip. Building the SDK and demo requires
neither npm nor a JavaScript compiler.

```sh
make
mkdir -p state
./build/videocalls check-config --config deploy/dev.json
./build/videocalls serve --config deploy/dev.json
```

Open **http://127.0.0.1:8443** in two browser windows, enter different names,
and join the same call ID. The local demo issues credentials on loopback.
For a production deployment, configure your chat origin, HTTPS certificate,
media address, TURN, and database using the
[deployment guide](docs/deployment.md).

<details>
<summary>Install a published binary</summary>

Install the latest release to `~/.local/bin/videocalls`. The installer checks
the downloaded executable before replacing an existing installation.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/videocalls/main/install.sh | sh
```

Pass `-s -- v0.3.0` to `sh` to install a specific version, or set
`VIDEOCALLS_BIN_DIR` to change the destination. Configuration and state live
outside the executable.

</details>

## Embed a call

Integrating Videocalls into an existing chat app? Give your coding agent
the [chat integration guide](docs/chat-integration.md). It covers the
authenticated backend routes, call UI lifecycle, deployment setup, and
two-user acceptance checks.

The chat server implements the same-origin join endpoint below. After
checking channel access, it calls the Videocalls
[join-credentials API](docs/api.md#join-credentials) as a trusted backend.
The returned join token is scoped to one participant, room generation, and
media node.

```js
import { createVideocalls } from "/sdk/v1/videocalls.mjs";

const calls = createVideocalls({
  async getJoinCredentials({ callId, signal }) {
    const response = await fetch(`/api/calls/${encodeURIComponent(callId)}/join`, {
      method: "POST",
      credentials: "same-origin",
      signal,
    });
    if (!response.ok) throw new Error("Could not join the call");
    return response.json();
  },
});

const room = await calls.join({
  callId: "team-sync",
  microphone: true,
  camera: true,
});

const dispose = calls.mount(document.querySelector("#call"), { room });
shareButton.onclick = () => room.startScreenShare({ mode: "detail" });
closeButton.onclick = () => {
  dispose();
  room.leave();
};
```

Load `/sdk/v1/call.css` for the supplied interface, or manage track playback
and visible tiles in your own UI. The script-tag bundle
`/sdk/v1/videocalls.js` exposes `window.Videocalls`.
The server also embeds `/sdk/v1/videocalls.d.ts`. See the
[SDK guide](docs/sdk.md) for events, capture, devices, and diagnostics.
The [browser SDK](docs/sdk.md#camera-background-effects) supports GPU-accelerated
portrait blur, standard blur, and custom background images on supported devices.
The [Android SDK](sdk/android/README.md) offers GPU-accelerated portrait and
standard blur.

## Deploy and operate

| I need to | See |
| --- | --- |
| Install on one server, configure certificates, or expose TURN on TCP 443 | [Deployment](docs/deployment.md) |
| Mint join credentials, place calls, or integrate moderation | [Control API](docs/api.md) |
| Integrate a custom call surface or inspect browser reports | [SDK](docs/sdk.md) |
| Understand signaling, packet forwarding, and the encryption boundary | [Transport and security](docs/transport.md) |
| Check browser support, reported capacity, and release gates | [Validation report](docs/validation.md) |
| See what ships in the release | [Release notes](docs/release-notes.md) |
| Inspect bundled dependencies and notices | [Dependency audit](docs/dependencies.md), [SPDX inventory](docs/sbom.spdx.json), [license texts](licenses/) |

The SFU terminates DTLS-SRTP on each leg. It processes decrypted RTP in
memory and encrypts it separately for each recipient. Deploy the SFU only
where you trust its operators with call media.

<details>
<summary>Build, test, and package</summary>

```sh
make test                        # HTTPS, placement, SDK and installer checks
npm ci
npx playwright install chromium firefox
make browser                     # Chromium, direct and both TURN transports
VC_BROWSER=firefox make browser  # Firefox direct interoperability
make image                       # Build the minimal OCI image
```

The dependency lock verifies source-archive SHA-256 values. CI builds the
musl-linked Linux binary on amd64 and arm64, checks its ELF metadata, and
tests it from a clean runner. The process contains the SDK, demo, and relay
worker code. Keep the configuration, TLS keys and SQLite state on persistent
storage.

From a clean, signed commit already on GitHub `main`,
`make release name=v0.3.0` publishes a signed tag and GitHub Release. The
release workflow runs integration and browser relay checks before attaching
the two binaries, SHA-256 digests, notices, and SPDX inventory, and publishing
the multi-platform image to GHCR. See the
[release gates](docs/validation.md#release-gates) before publishing.

</details>

MIT. The cover artwork was generated with Runware.
