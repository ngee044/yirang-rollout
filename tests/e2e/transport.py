import json
import os
import signal
import socket
import subprocess
import sys
import time
from collections import Counter
from contextlib import contextmanager
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Event, Thread

HOST = "127.0.0.1"


class Queues(HTTPServer):
    def __init__(self):
        super().__init__((HOST, 0), Handler)
        self.endpoint = f"http://{HOST}:{self.server_port}"
        self.commands = self.endpoint + "/000000000000/commands"
        self.results = self.endpoint + "/000000000000/results"
        self.calls = Counter()
        self.messages = {}
        self.deleted = Event()
        self.blocked = Event()
        self.release = Event()
        self.hold = None
        self.omit_id = False

    def respond(self, operation, request):
        queue = request["QueueUrl"]
        if operation == "ReceiveMessage" and queue == self.hold:
            self.blocked.set()
            self.release.wait(15)
            if queue == self.results:
                return 200, {}
        key = (queue, operation)
        self.calls[key] += 1
        if self.calls[key] <= 2:
            return 503, {"__type": "ServiceUnavailable", "message": "retry test"}
        if operation == "SendMessage":
            self.messages[queue] = request["MessageBody"]
            if self.omit_id:
                return 200, {}
            return 200, {"MessageId": "retry-test"}
        if operation == "ReceiveMessage":
            if queue not in self.messages:
                return 200, {}
            message = {
                "Body": self.messages.pop(queue),
                "MessageId": "retry-test",
                "ReceiptHandle": "receipt",
            }
            return 200, {"Messages": [message]}
        if operation == "DeleteMessage" and request["ReceiptHandle"] == "receipt":
            self.deleted.set()
            return 200, {}
        if operation == "DeleteMessageBatch":
            return 200, {"Successful": [{"Id": request["Entries"][0]["Id"]}]}
        return 400, {}


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        operation = self.headers["X-Amz-Target"].split(".")[-1]
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        code, body = self.server.respond(operation, request)
        data = json.dumps(body).encode()
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/x-amz-json-1.0")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            if not self.server.release.is_set():
                raise

    def log_message(self, *args):
        pass


@contextmanager
def process(args, env, workspace, log):
    with log.open("wb") as output:
        child = subprocess.Popen(
            args, env=env, cwd=workspace, stdout=output, stderr=output
        )
        try:
            yield child
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(12)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                    raise


def wait_for_log(child, log, marker):
    deadline = time.monotonic() + 10
    while child.poll() is None and time.monotonic() < deadline:
        if marker in log.read_text():
            return
        time.sleep(0.05)
    raise RuntimeError(f"Missing {marker} in {log.read_text()}")


def response(connection, expected):
    reply = connection.getresponse()
    body = json.loads(reply.read())
    if reply.status != expected or not body["success"]:
        raise RuntimeError(body)
    return body["data"]


def delivery(queues, port, workspace, env):
    command = {"command": "current_status", "payload": {"request_id": "retry"}}
    api = HTTPConnection(HOST, port, timeout=30)
    api.request(
        "POST",
        "/api/v1/commands",
        json.dumps(command),
        {"Content-Type": "application/json"},
    )
    if response(api, 202)["published"] != 1:
        raise RuntimeError("Publish failed")
    api.close()

    config = {
        "device_id": "retry-device",
        "queue_url": queues.commands,
        "result_queue_url": queues.results,
        "queue_endpoint": queues.endpoint,
        "poll_wait_seconds": 1,
        "version_root": str(workspace / "versions"),
        "service_root": str(workspace / "service"),
        "s3_bucket": "unused",
    }
    path = workspace / "agent.json"
    path.write_text(json.dumps(config))
    log = workspace / "agent.log"
    agent = Path(sys.argv[2]).resolve()
    with process([agent, "--config_path", path], env, workspace, log) as child:
        if not queues.deleted.wait(55):
            raise RuntimeError(
                f"No command acknowledgement {queues.calls} {log.read_text()}"
            )
    if child.returncode != 0:
        raise RuntimeError(log.read_text())
    api.request("GET", "/api/v1/results")
    reports = response(api, 200)["reports"]
    api.close()
    if (
        len(reports) != 1
        or reports[0]["request_id"] != "retry"
        or not reports[0]["success"]
    ):
        raise RuntimeError(reports)
    for queue, delete in (
        (queues.commands, "DeleteMessage"),
        (queues.results, "DeleteMessageBatch"),
    ):
        for operation in ("SendMessage", "ReceiveMessage", delete):
            count = queues.calls[queue, operation]
            if count < 3 or (operation != "ReceiveMessage" and count != 3):
                raise RuntimeError(queues.calls)
    print(
        "PASS SQS command and result delivery after two HTTP 503 responses per operation"
    )
    queues.omit_id = True
    command["payload"]["request_id"] = "unconfirmed"
    api.request(
        "POST",
        "/api/v1/commands",
        json.dumps(command),
        {"Content-Type": "application/json"},
    )
    reply = api.getresponse()
    body = json.loads(reply.read())
    api.close()
    queues.omit_id = False
    if (
        reply.status != 502
        or body["success"]
        or body["error"]["code"] != "PUBLISH_FAILED"
        or body["error"]["request_id"] != "unconfirmed"
        or json.loads(queues.messages[queues.commands])["payload"]["request_id"]
        != "unconfirmed"
    ):
        raise RuntimeError(body)
    print("PASS SQS response without a message ID preserves the request ID on failure")

    queues.hold = queues.commands
    queues.deleted.clear()
    sent = queues.calls[queues.results, "SendMessage"]
    with process([agent, "--config_path", path], env, workspace, log) as child:
        try:
            if not queues.blocked.wait(10):
                raise TimeoutError("No pending long poll")
            child.terminate()
            wait_for_log(child, log, "stop requested")
        finally:
            queues.release.set()
        if child.wait(12) != 0:
            raise RuntimeError(log.read_text())
    if queues.commands in queues.messages:
        raise RuntimeError("The long poll did not return the queued command")
    if queues.deleted.is_set() or queues.calls[queues.results, "SendMessage"] != sent:
        raise RuntimeError(f"Handled command during shutdown: {log.read_text()}")
    queues.blocked.clear()
    queues.release.clear()
    print("PASS agent leaves a command received after SIGTERM unacknowledged")


def check(queues, workspace, expire):
    with socket.socket() as listener:
        listener.bind((HOST, 0))
        port = listener.getsockname()[1]
    env = {
        "PATH": os.environ["PATH"],
        "HOME": str(workspace),
        "DEVICE_QUEUES": json.dumps([{"name": "retry-device", "url": queues.commands}]),
        "AWS_ENDPOINT_URL": queues.endpoint,
        "AWS_ACCESS_KEY_ID": "test",
        "AWS_SECRET_ACCESS_KEY": "test",
        "AWS_REGION": "us-east-1",
        "AWS_EC2_METADATA_DISABLED": "true",
        "RESULT_QUEUE_URL": queues.results,
        "RESULT_HISTORY_PATH": str(workspace / "history.json"),
        "SHUTDOWN_TIMEOUT_SECONDS": "1" if expire else "5",
        "PORT": str(port),
    }
    log = workspace / "api.log"
    with process([Path(sys.argv[1]).resolve()], env, workspace, log) as api:
        wait_for_log(api, log, '"listening"')
        if not expire:
            delivery(queues, port, workspace, env)
        queues.hold = queues.results
        client = HTTPConnection(HOST, port, timeout=10)
        try:
            client.request("GET", "/api/v1/results")
            if not queues.blocked.wait(5):
                raise TimeoutError("No in-flight request")
            api.send_signal(signal.SIGINT if expire else signal.SIGTERM)
            wait_for_log(api, log, '"shutdown requested"')
            if not expire:
                queues.release.set()
                response(client, 200)
            expected = (
                "graceful shutdown: context deadline exceeded"
                if expire
                else '"stopped"'
            )
            if api.wait(8) != int(expire) or expected not in log.read_text():
                raise RuntimeError(log.read_text())
        finally:
            queues.release.set()
            client.close()
    print("PASS SIGINT shutdown timeout" if expire else "PASS SIGTERM request drained")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: transport.py PATH_TO_API PATH_TO_AGENT")
    for expire in (False, True):
        with TemporaryDirectory() as root, Queues() as queues:
            worker = Thread(target=queues.serve_forever)
            worker.start()
            try:
                check(queues, Path(root), expire)
            finally:
                queues.shutdown()
                worker.join()
