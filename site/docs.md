# Documentation

Set up a local room, connect the browser SDK to your app, and deploy a Videocalls server.

## Local quickstart

Install a C and C++ toolchain, CMake 3.22 or later, Python 3, OpenSSL 3 development headers, curl, and unzip.

```sh
git clone https://github.com/mattmezza/videocalls.git
cd videocalls
make
mkdir -p state
./build/videocalls check-config --config deploy/dev.json
./build/videocalls serve --config deploy/dev.json
```

Open **http://127.0.0.1:8443** in two browser windows. Enter different names and join the same call ID. The development server issues local join credentials. See [deployment](deployment.md) to configure certificates, media, and TURN for remote clients.

## Integrate with your app

- [Chat integration guide](chat-integration.md) is the starting point for developers and coding agents integrating Videocalls into an existing chat system.
- [Browser SDK](sdk.md) covers capture, rendering, events, and the embeddable call interface.
- [Control API](api.md) covers room placement, scoped join credentials, moderation, and webhooks.
- [Transport and security](transport.md) describes signaling, media forwarding, and trust boundaries.

## Operate a server

- [Deployment](deployment.md) covers single-host, split-role, and container deployments.
- [Validation and capacity](validation.md) records measured workloads, browser coverage, and release gates.
- [Dependency audit](dependencies.md) lists bundled libraries and license notices.
- [Release notes](release-notes.md) describe what ships in the release.

## Preview the docs site locally

Run `npm ci` and `npm run site` from the repository root. Serve `dist/site` over HTTP to try the static site and browser demo locally.

```sh
python3 -m http.server --directory dist/site 8080
```
