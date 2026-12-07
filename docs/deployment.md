# Deploy videocalls

## One Linux host

1. Install `videocalls` on Linux x86-64 or arm64. Create a service user
   named `videocalls` and copy [the systemd unit](../deploy/videocalls.service)
   to `/etc/systemd/system/`.
2. Copy [single-host.json](../deploy/single-host.json) to
   `/etc/videocalls/config.json`. Set the browser's precise HTTPS Origin,
   the public signaling URL, and the node's routable IPv4 address.
   Generate a different random secret for each key, for example
   `openssl rand -hex 32`. Restrict access to these files.
3. Put the HTTPS full certificate chain followed by its private key in
   the configured `tlsPem` file. Give the HTTP and TURN names certificates
   valid for their DNS names. Set up renewal with your certificate issuer.
4. Copy [turn.conf](../deploy/turn.conf) to `/etc/videocalls/turn.conf`.
   Set the listening and relay IPs, certificate paths, allowed SFU addresses,
   and the same TURN secret as the JSON config. The worker uses authenticated,
   quota-limited UDP allocations and can carry them over TLS.
5. Run `systemctl daemon-reload` and `systemctl enable --now videocalls`.
   Check `/healthz`, `/readyz`, and the journal. Test a browser join with
   direct UDP and a forced relay connection before enabling the integration.

The app binds a UDP port per peer. Allow these example ports on the host
and in any external firewall.

| Traffic | Example ports | Notes |
| --- | --- | --- |
| HTTPS and WSS | TCP 8443 | Direct or through a reverse proxy that supports WebSocket upgrades |
| SFU media | UDP 40000–40511 | Forward the same numbered inbound and outbound ports through NAT |
| STUN and TURN/UDP | UDP 3478 | Advertise the externally reachable relay hostname |
| TURN/TLS | TCP 5349 or TCP 443 | Use a dedicated address on port 443 or TCP passthrough using a separate hostname |
| TURN allocation range | UDP 42000–42511 | Open the needed range between the relay and the explicitly allowed SFU addresses |

Set `mediaBind` to the local address and `mediaPublicIp` to the mapped
public address. Set coturn `external-ip=PUBLIC/PRIVATE` when it sits behind
a static, port-preserving NAT. Test the advertised address from outside the
NAT. An HTTP reverse proxy carries API and signaling. The SFU UDP range
and TURN require separate network routing. On TCP 443 the relay listener
needs permission to bind the low port, for example through a service
capability or a dedicated 443-to-5349 TCP passthrough. Hostnames must
resolve to the address reached for each protocol.

`all` runs one reactor process for HTTP, control and media and one coturn
worker when `turnConfig` is set. The worker runs code shipped inside the
same binary. Run `serve --role turn` with [relay.json](../deploy/relay.json)
for a relay-only deployment. The parent process supervises the worker and
exits on relay failure in that role. Worker listeners and traffic should
also be observed through external checks.

## Split control, media, and relay

Use [control.json](../deploy/control.json) on one authoritative control
process and [media.json](../deploy/media.json) on each media node. The
controller and node must agree on node ID, join secret and heartbeat
secret. Give each media node its own addresses, signaling URL and
profile. Configure the relay's permitted destinations for every media node.

The media process sends authenticated heartbeats with the current snapshot
and observed usage about every three seconds. The control process
considers a heartbeat stale after 15 seconds. Reserve egress, ingress and
packet budget conservatively. The configured budget applies to the node
across its calls. Active rooms keep placement when a node begins draining.
Invoke the recovery endpoint to use a different node after a failure.
The client fetches fresh credentials and restarts media when it receives
the reconnect state.

The control URL and webhook destination use the configured `caFile`
(default `/etc/ssl/certs/ca-certificates.crt`) to verify outbound TLS.
Mount that trust bundle at the configured path when using those features
in the minimal OCI image. The controller's SQLite database persists placement
across restarts. An external provisioner must re-register its temporary
nodes after the controller restarts.

## Lifecycle and metrics

`SIGUSR1` drains placement immediately and preserves existing sessions.
`SIGHUP` rereads and atomically applies configured node drain flags. Listener
addresses, profiles, credentials, certificate files and relay settings
require a restart. `SIGTERM` starts drain and allows up to ten seconds
for active sessions to leave. Run `check-config` before shipping config
changes. Reserve room capacity only on healthy nodes and end old calls
to reclaim their active reservation.

Prometheus scrapes `/metrics` with the API key on control/all or the node
heartbeat key on media. Exported counters include encrypted media ingress
and egress separately, packet counts, overload drops, joins, auth failures,
PLI requests and cached retransmissions. Structured logs include startup,
drain, reload, shutdown and disconnect reason. Use browser diagnostics for
selected ICE path, RTT, jitter, observed loss and negotiated dimensions.
Coturn logs allocation lifecycle events. The application does not yet
export worker network counters or track Linux resource use directly.

## OCI

Each published release ships an image for Linux amd64 and arm64. Pull the
release tag to select the image for your host architecture automatically.

```sh
docker pull "ghcr.io/mattmezza/videocalls:${VIDEOCALLS_TAG:?Set VIDEOCALLS_TAG to a published release tag}"
```

GHCR defaults new packages to private visibility. Anonymous pulls are
available once the package owner sets it to public.

The image runs as UID/GID 65532. Mount configuration and keys read-only at
`/etc/videocalls` and a writable volume at `/var/lib/videocalls`. A Linux
host-network deployment keeps configured media ports and advertisements
predictable. The image contains the executable and license texts. The
application requires a Linux proc filesystem to launch
the embedded relay worker.
