# Release notes

## 0.1.0 preview

- One C17 Linux executable embeds the HTTPS/WSS service, an Opus/VP8 SFU,
  a quota-limited coturn worker, plain JavaScript SDK, and browser demo.
- Calls support device selection, microphone mute, camera visibility and
  pins, a ten-track audio stage, and a single active screen presenter.
- One-host SQLite and split node deployments share a versioned control API,
  scoped joins, deterministic reservations, draining, and disruptive
  host-initiated room recovery.
- Native Linux amd64 and arm64 CI produces static preview executables.
  The repository includes a scratch OCI build, systemd unit, installer,
  dependency inventory, and deployment examples.

See the [validation report](validation.md) for measured workloads,
interop results and outstanding release gates.
