#!/bin/sh
# Run the service and browser workload in isolated network namespaces.
set -eu
case "${1:-meeting}" in
    meeting|loss|limited|blocked|livekit) scenario=${1:-meeting} ;;
    *) printf '%s\n' 'Usage: sh tests/network.sh meeting|loss|limited|blocked|livekit [server-image]' >&2; exit 2 ;;
esac
server_image=${2:-videocalls-build:amd64}
client_image=videocalls-browser-test:1.56.1
mkdir -p build
workspace=$(pwd)
scratch=$(mktemp -d "$workspace/build/network.XXXXXXXX")
name=videocalls-net-$(basename "$scratch" | cut -d. -f2)
network=$name
server=$name-server
server_cpus=${VC_SERVER_CPUS:-1}
server_memory=${VC_SERVER_MEMORY:-250m}
clients=${VC_CLIENTS:-10}
sampler=
mkdir -m 755 "$scratch/mount"
mount=$scratch/mount

cleanup() {
    if [ -n "$sampler" ]; then kill "$sampler" 2>/dev/null || :; fi
    docker rm -f "$server" >/dev/null 2>&1 || :
    docker network rm "$network" >/dev/null 2>&1 || :
    rm -rf "$scratch"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
docker build -q -t "$client_image" -f - . >&2 <<'DOCKER'
FROM mcr.microsoft.com/playwright:v1.56.1-noble
RUN apt-get update && apt-get install -y --no-install-recommends iproute2 iptables && rm -rf /var/lib/apt/lists/*
DOCKER

docker network create "$network" >/dev/null
subnet=$(docker network inspect "$network" --format '{{(index .IPAM.Config 0).Subnet}}')
ip=$(python3 -c 'import ipaddress, sys; print(ipaddress.ip_network(sys.argv[1])[20])' "$subnet")
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$mount/key.pem" -out "$mount/cert.pem"   -days 1 -subj /CN=calls.test -addext "subjectAltName=DNS:calls.test,IP:$ip" 2>/dev/null
cat "$mount/cert.pem" "$mount/key.pem" > "$mount/combined.pem"
# The disposable key and config are readable only in this per-test directory and its mounted containers.
chmod 644 "$mount"/key.pem "$mount"/combined.pem
api=$(openssl rand -hex 32)
join=$(openssl rand -hex 32)
relay=$(openssl rand -hex 32)
python3 - "$mount" "$ip" "$api" "$join" "$relay" "$clients" <<'PY'
import json
from pathlib import Path
import sys

directory, addr, api, join, relay, clients = sys.argv[1:]
config = json.loads(Path("deploy/single-host.json").read_text())
config.update(origin="https://calls.test:8443", tlsPem="/fixture/combined.pem",
              database="/var/lib/videocalls/rooms.db", apiKey=api, mediaPublicIp=addr,
              turnConfig="/fixture/turn.conf", turnSecret=relay)
config["nodes"][0].update(signalingUrl="wss://calls.test:8443/v1/signal", joinSecret=join,
                          stunUrl="stun:calls.test:3478", turnUdpUrl="turn:calls.test:3478?transport=udp",
                          turnTlsUrl="turns:calls.test:5349?transport=tcp")
if int(clients) > 24:
    config["profiles"]["large"] = json.loads(Path("deploy/control.json").read_text())["profiles"]["large"]
    config["nodes"][0]["profile"] = "large"
Path(directory, "config.json").write_text(json.dumps(config))
turn = Path("deploy/turn.conf").read_text().replace("203.0.113.20", addr)
turn = turn.replace("turn.example.com", "calls.test").replace("replace-with-random-turn-key", relay)
turn = turn.replace("/etc/videocalls/turn-fullchain.pem", "/fixture/cert.pem")
turn = turn.replace("/etc/videocalls/turn-privkey.pem", "/fixture/key.pem")
Path(directory, "turn.conf").write_text(turn)
PY

if [ "$scenario" = livekit ]; then
  cat > "$mount/livekit.yaml" <<CONFIG
port: 7880
bind_addresses: ["0.0.0.0"]
prometheus_port: 6789
rtc:
  node_ip: $ip
  use_external_ip: false
  udp_port: 7882
  tcp_port: 7881
keys:
  local-test: $api
CONFIG
  docker run -d --name "$server" --network "$network" --ip "$ip" --cpus="$server_cpus" --memory="$server_memory" \
    --mount "type=bind,source=$mount,target=/fixture,readonly" \
    livekit/livekit-server:v1.13.11@sha256:25cd902de7cacbd5f1f779f6a6ac1eae20ba8f56b0935934ce6b0ab80d1e3d20 \
    --config /fixture/livekit.yaml >/dev/null
  browser_address=127.0.0.1
else
  docker run -d --name "$server" --network "$network" --network-alias calls.test --ip "$ip" \
    --cpus="$server_cpus" --memory="$server_memory" --tmpfs /var/lib/videocalls:uid=65532,gid=65532,mode=0700 \
    --mount "type=bind,source=$mount,target=/fixture,readonly" \
    "$server_image" serve --config /fixture/config.json >/dev/null
  browser_address=$ip
fi

pid=$(docker inspect "$server" --format '{{.State.Pid}}')
group=$(awk -F: '$1==0 {print $3}' "/proc/$pid/cgroup")
cgroup=/sys/fs/cgroup$group
docker inspect "$server" --format 'CPU quota {{.HostConfig.NanoCpus}}, memory limit {{.HostConfig.Memory}} bytes' >&2
if [ -r "$cgroup/cgroup.procs" ]; then
  (
    while [ -d "$cgroup" ]; do
      awk '/^VmRSS:/ {size += $2} END {print size+0}' $(sed -n 's|^\([0-9][0-9]*\)$|/proc/\1/status|p' "$cgroup/cgroup.procs") /dev/null 2>/dev/null || :
      sleep 1
    done
  ) > "$scratch/rss" &
  sampler=$!
fi
if ! docker run --rm --network "$network" --add-host "calls.test:$browser_address" \
  --cap-add NET_ADMIN --shm-size=768m --memory="${VC_GENERATOR_MEMORY:-6g}" \
  --mount "type=bind,source=$workspace,target=/workspace" \
  --mount "type=bind,source=$mount,target=/fixture,readonly" \
  -w /workspace -e "VC_API_KEY=$api" -e "VC_SCENARIO=$scenario" -e "VC_NODE_IP=$ip" -e VC_TEST_NAMESPACE=1 \
  -e VC_BASE_URL=https://calls.test:8443 -e NODE_EXTRA_CA_CERTS=/fixture/cert.pem \
  -e "VC_DURATION=${VC_DURATION:-20}" -e "VC_CLIENTS=$clients" -e "VC_CHURN=${VC_CHURN:-0}" \
  "$client_image" sh -eu -c '
    if [ "$VC_SCENARIO" = livekit ]; then
      export VC_LIVEKIT_HOST="$VC_NODE_IP" VC_LIVEKIT_KEY=local-test VC_LIVEKIT_SECRET="$VC_API_KEY"
      for i in $(seq 1 40); do
        curl -fsS "http://$VC_LIVEKIT_HOST:7880/" >/dev/null 2>&1 && break
        sleep .25
      done
      exec node tests/benchmark.mjs
    fi
    for i in $(seq 1 40); do
      curl -fsS --cacert /fixture/cert.pem https://calls.test:8443/readyz >/dev/null 2>&1 && break
      sleep .25
    done
    curl -fsS --cacert /fixture/cert.pem https://calls.test:8443/readyz >/dev/null
    case "$VC_SCENARIO" in
      blocked)
        iptables -A OUTPUT -p udp ! --dport 53 -j DROP
        export VC_MODE=tls VC_ALLOW_DIRECT=1
        exec node tests/browser.mjs
        ;;
      loss)
        tc qdisc add dev eth0 root netem delay 55ms 12ms loss 1% reorder 3% 25%
        exec node tests/benchmark.mjs
        ;;
      meeting|limited) exec node tests/benchmark.mjs ;;
    esac
  '; then
    docker logs "$server" >&2
    exit 1
fi
for metric in memory.peak memory.current cpu.stat; do
    path=$cgroup/$metric
    if [ -r "$path" ]; then
        printf '%s\n' "$metric" >&2
        cat "$path" >&2
    fi
done
if [ -s "$scratch/rss" ]; then
    printf 'peak_process_tree_rss_kib\n' >&2
    awk '$1>max {max=$1} END {print max+0}' "$scratch/rss" >&2
fi
docker stats --no-stream "$server" --format 'Service tree: {{.MemUsage}} RAM, {{.CPUPerc}} CPU, {{.NetIO}} net I/O' >&2
