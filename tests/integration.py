import concurrent.futures
import contextlib
import hmac
import http.server
import json
import pathlib
import queue
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request

BIN = pathlib.Path(sys.argv.pop(1)).resolve()
ROOT = pathlib.Path(__file__).resolve().parents[1]
KEY = "local-integration-api-key-with-length"
DEV = json.loads((ROOT / "deploy/dev.json").read_text())
LARGE = {"maxParticipantsPerRoom": 100, "ingressBudgetMbps": 200,
         "egressBudgetMbps": 850, "packetBudgetPps": 180000}


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def url(port, scheme="http"):
    return f"{scheme}://127.0.0.1:{port}"


def request(base, method, path, body=None, key=KEY, context=None, origin=None):
    headers = {}
    if key:
        headers["Authorization"] = f"Bearer {key}"
    if origin:
        headers["Origin"] = origin
    if body is not None:
        headers["Content-Type"] = "application/json"
        body = json.dumps(body).encode()
    req = urllib.request.Request(base + path, data=body, headers=headers, method=method)
    try:
        info = urllib.request.urlopen(req, timeout=3, context=context)
    except urllib.error.HTTPError as error:
        info = error
    with info:
        data = info.read()
        return info.status, json.loads(data) if info.headers.get_content_type() == "application/json" else data


def wait(function, timeout=15):
    start = time.monotonic()
    while time.monotonic() - start < timeout:
        try:
            result = function()
            if result:
                return result
        except OSError:
            pass
        time.sleep(0.07)
    raise AssertionError("Service state did not converge")


@contextlib.contextmanager
def service(path, role, base, context=None):
    with open(path.with_suffix(".log"), "w+") as logs:
        proc = subprocess.Popen([BIN, "serve", "--role", role, "--config", path], stdout=logs, stderr=logs)
        try:
            wait(lambda: request(base, "GET", "/healthz", context=context)[0] == 200)
            yield proc
        except BaseException:
            logs.seek(0)
            sys.stderr.write(logs.read())
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=12)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise


class Integration(unittest.TestCase):
    def test_secure_api_and_reload(self):
        with tempfile.TemporaryDirectory() as temp, contextlib.ExitStack() as stack:
            directory = pathlib.Path(temp)
            port = free_port()
            base = url(port, "https")
            proc = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                                   "-keyout", directory / "key.pem", "-out", directory / "cert.pem",
                                   "-days", "1", "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
                                  capture_output=True, check=True)
            self.assertEqual(proc.returncode, 0)
            pem = directory / "combined.pem"
            pem.write_bytes((directory / "cert.pem").read_bytes() + (directory / "key.pem").read_bytes())
            context = ssl.create_default_context(cafile=directory / "cert.pem")
            webhook_key = "local-integration-webhook-key-with-length"
            delivered = queue.Queue()

            class Webhook(http.server.BaseHTTPRequestHandler):
                def do_POST(self):
                    body = self.rfile.read(int(self.headers["Content-Length"]))
                    event_id = self.headers["X-Videocalls-Event"]
                    signature = self.headers["X-Videocalls-Signature"]
                    code = 503 if not self.server.first_received else 204
                    self.server.first_received = True
                    self.send_response(code)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    delivered.put((event_id, signature, body))

                def log_message(self, _format, *_args):
                    pass

            webhook = stack.enter_context(http.server.HTTPServer(("127.0.0.1", 0), Webhook))
            webhook.first_received = False
            receiver_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            receiver_context.load_cert_chain(directory / "cert.pem", directory / "key.pem")
            webhook.socket = receiver_context.wrap_socket(webhook.socket, server_side=True)
            worker = threading.Thread(target=webhook.serve_forever, daemon=True)
            worker.start()
            stack.callback(worker.join)
            stack.callback(webhook.shutdown)
            config = json.loads(json.dumps(DEV))
            config.update(listen=f"127.0.0.1:{port}", origin=base, insecureLoopback=False,
                          demo=False, database=str(directory / "rooms.db"), tlsPem=str(pem), apiKey=KEY,
                          webhookUrl=url(webhook.server_port, "https") + "/events", webhookSecret=webhook_key,
                          caFile=str(directory / "cert.pem"))
            config["nodes"][0]["signalingUrl"] = f"wss://127.0.0.1:{port}/v1/signal"
            path = directory / "all.json"
            path.write_text(json.dumps(dict(config, tlsPem=str(directory / "cert.pem"))))
            self.assertNotEqual(subprocess.run([BIN, "check-config", "--config", path],
                                               capture_output=True).returncode, 0)
            path.write_text(json.dumps(config))
            subprocess.run([BIN, "check-config", "--config", path], check=True, capture_output=True)

            def call(method, target, data=None, **options):
                return request(base, method, target, data, context=context, **options)

            with service(path, "all", base, context) as running:
                self.assertEqual(call("GET", "/sdk/v1/videocalls.js")[0], 200)
                self.assertEqual(call("GET", "/metrics", key=None)[0], 401)
                self.assertEqual(call("POST", "/v1/rooms", {"id": "test"}, key=None)[0], 401)
                self.assertEqual(call("POST", "/v1/rooms", {"id": "test", "expectedParticipants": 1})[0], 400)
                self.assertEqual(call("POST", "/v1/rooms", {"id": "test"})[0], 201)
                event = delivered.get(timeout=5)
                self.assertEqual(delivered.get(timeout=5), event)
                event_id, signature, body = event
                self.assertEqual(json.loads(body)["type"], "room.created")
                expected_signature = hmac.digest(webhook_key.encode(), event_id.encode() + b"." + body, "sha256").hex()
                self.assertEqual(signature, "sha256=" + expected_signature)
                self.assertEqual(call("PATCH", "/v1/rooms/test", {"expectedParticipants": 12})[1]["generation"], 2)
                code, creds = call("POST", "/v1/rooms/test/join-credentials", {"participantId": "alex", "permissions": 7})
                self.assertEqual(code, 200)
                self.assertTrue(creds["token"].startswith("vc1.test.alex.dev.2.7.12."))
                self.assertEqual(call("DELETE", "/v1/rooms/test/participants/alex")[0], 200)
                self.assertEqual(call("POST", "/v1/rooms/test/join-credentials", {"participantId": "alex"})[0], 403)
                self.assertEqual(call("DELETE", "/v1/rooms/test")[1]["state"], "ended")
                self.assertEqual(call("POST", "/v1/rooms/test/join-credentials", {"participantId": "alex"})[0], 410)
                config["nodes"][0]["draining"] = True
                path.write_text(json.dumps(config))
                running.send_signal(signal.SIGHUP)
                wait(lambda: call("GET", "/readyz")[0] == 503)
                self.assertEqual(call("POST", "/v1/rooms", {"id": "blocked"})[0], 503)
                path.write_text("{")
                running.send_signal(signal.SIGHUP)
                self.assertEqual(call("GET", "/readyz")[0], 503)
                config["nodes"][0]["draining"] = False
                path.write_text(json.dumps(config))
                running.send_signal(signal.SIGHUP)
                wait(lambda: call("GET", "/readyz")[0] == 200)
                running.send_signal(signal.SIGUSR1)
                wait(lambda: call("GET", "/readyz")[0] == 503)

            with service(path, "all", base, context):
                self.assertEqual(call("GET", "/v1/rooms/test")[1]["state"], "ended")

    def test_placement_idempotency_and_recovery(self):
        with tempfile.TemporaryDirectory() as temp, contextlib.ExitStack() as stack:
            directory = pathlib.Path(temp)
            cp, sp, lp = [free_port() for _ in range(3)]
            config = json.loads(json.dumps(DEV))
            config.update(listen=f"127.0.0.1:{cp}", origin=url(cp), demo=False,
                          database=str(directory / "rooms.db"), apiKey=KEY)
            config.pop("nodeId")
            config["profiles"]["large"] = LARGE
            profiles = [("small", "standard", sp), ("large", "large", lp)]
            config["nodes"] = [
                {"id": name, "profile": profile, "region": "eu",
                 "signalingUrl": f"ws://127.0.0.1:{port}/v1/signal",
                 "joinSecret": "local-join-key-long-enough-for-test-" + name,
                 "heartbeatSecret": "local-heartbeat-key-long-enough-for-test-" + name}
                for name, profile, port in profiles
            ]
            path = directory / "control.json"
            path.write_text(json.dumps(config))
            stack.enter_context(service(path, "control", url(cp)))
            def call(method, path, body=None, **kwargs):
                return request(url(cp), method, path, body, **kwargs)

            waiting = call("POST", "/v1/rooms", {"id": "waiting", "expectedParticipants": 100,
                                                   "region": "eu", "allowProvisioning": True})
            self.assertEqual(waiting[0], 202)
            self.assertEqual(waiting[1]["state"], "waiting")
            self.assertEqual(call("POST", "/v1/rooms/waiting/join-credentials",
                                  {"participantId": "guest"})[1]["error"], "room_waiting")

            nodes = {}
            for node, (_, _, port) in zip(config["nodes"], profiles, strict=True):
                media = dict(config, listen=f"127.0.0.1:{port}", nodeId=node["id"], nodes=[node], controlUrl=url(cp))
                media_path = directory / f"{node['id']}.json"
                media_path.write_text(json.dumps(media))
                nodes[node["id"]] = stack.enter_context(service(media_path, "media", url(port)))


            temporary = {
                "id": "tmp", "region": "eu", "profile": "large",
                "signalingUrl": f"ws://127.0.0.1:{free_port()}/v1/signal",
                "joinSecret": "long-temporary-node-join-key-test",
                "heartbeatSecret": "long-temporary-heartbeat-key-test",
                "draining": True,
            }
            self.assertEqual(call("POST", "/v1/nodes", temporary, key=None)[0], 401)
            self.assertEqual(call("POST", "/v1/nodes", temporary)[0], 201)
            self.assertEqual(call("POST", "/v1/nodes", temporary)[0], 200)
            wait(lambda: all(n["healthy"] for n in call("GET", "/v1/nodes")[1]["nodes"][:2]))
            self.assertEqual(call("DELETE", "/v1/rooms/waiting")[0], 200)
            self.assertEqual(call("POST", "/v1/nodes/heartbeat", {"id": "large"})[0], 401)
            with concurrent.futures.ThreadPoolExecutor(max_workers=12) as workers:
                replies = list(workers.map(lambda _: call("POST", "/v1/rooms",
                                            {"id": "one", "region": "eu", "expectedParticipants": 10}), range(24)))
            self.assertEqual(sum(code == 201 for code, _ in replies), 1)
            self.assertTrue(all(room["nodeId"] == "small" for _, room in replies))
            self.assertEqual(call("POST", "/v1/rooms", {"id": "big", "expectedParticipants": 100})[1]["nodeId"], "large")
            self.assertEqual(call("POST", "/v1/rooms", {"id": "one", "expectedParticipants": 12})[0], 409)
            join = {"participantId": "alex", "permissions": 7}
            code, creds = call("POST", "/v1/rooms/one/join-credentials", join)
            self.assertEqual(code, 200)
            old_token = creds["token"]
            old_key = config["nodes"][0]["heartbeatSecret"]
            self.assertEqual(call("POST", "/v1/nodes/admit", {"id": "small", "token": old_token}, key=old_key)[0], 200)
            nodes["small"].send_signal(signal.SIGUSR1)
            wait(lambda: call("GET", "/v1/nodes")[1]["nodes"][0]["draining"])
            self.assertEqual(call("GET", "/v1/rooms/one")[1]["nodeId"], "small")
            nodes["small"].terminate()
            nodes["small"].wait(timeout=5)
            move = {"operationId": "move-1", "generation": 1}
            # Release the independent large allocation to make capacity available for the move.
            self.assertEqual(call("DELETE", "/v1/rooms/big")[0], 200)
            moved = call("POST", "/v1/rooms/one/recover", move)
            self.assertEqual(moved[1]["nodeId"], "large")
            self.assertEqual(moved[1]["generation"], 2)
            self.assertEqual(call("POST", "/v1/rooms/one/recover", move), moved)
            self.assertEqual(call("POST", "/v1/nodes/admit", {"id": "small", "token": old_token}, key=old_key)[0], 401)
            self.assertTrue(call("POST", "/v1/rooms/one/join-credentials", join)[1]["token"].startswith("vc1.one.alex.large.2."))


if __name__ == "__main__":
    unittest.main()
