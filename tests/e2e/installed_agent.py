import argparse
import json
import time
import uuid
from http.client import HTTPConnection
from pathlib import Path

ENDPOINT = "http://127.0.0.1:9324"
DEVICE = "package-test"
COMMANDS = f"{ENDPOINT}/000000000000/yirang-install"
RESULTS = f"{COMMANDS}-results"


def sqs(action, **fields):
    connection = HTTPConnection("127.0.0.1", 9324, timeout=5)
    try:
        connection.request(
            "POST",
            "/",
            json.dumps(fields),
            {
                "Content-Type": "application/x-amz-json-1.0",
                "X-Amz-Target": "AmazonSQS." + action,
            },
        )
        response = connection.getresponse()
        body = response.read()
        if response.status != 200:
            raise RuntimeError(f"ElasticMQ {action} returned {response.status}")
        return json.loads(body or b"{}")
    finally:
        connection.close()


def prepare(path):
    config = json.loads(path.read_text(encoding="utf-8"))
    if (
        path.is_symlink()
        or config["device_id"]
        or config["queue_url"]
        or config["s3_bucket"]
    ):
        raise RuntimeError("Package tests require a fresh installation")
    deadline = time.monotonic() + 45
    while True:
        try:
            for queue in (COMMANDS, RESULTS):
                response = sqs("CreateQueue", QueueName=queue.rsplit("/", 1)[1])
                if response["QueueUrl"] != queue:
                    raise RuntimeError("Unexpected queue endpoint")
            break
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.5)
    config.update(
        device_id=DEVICE,
        queue_url=COMMANDS,
        result_queue_url=RESULTS,
        queue_endpoint=ENDPOINT,
        s3_bucket="yirang-e2e",
        s3_endpoint="http://127.0.0.1:8333",
        poll_wait_seconds=1,
    )
    path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")


def check_status():
    request_id = uuid.uuid4().hex
    command = {"command": "current_status", "payload": {"request_id": request_id}}
    sqs("SendMessage", QueueUrl=COMMANDS, MessageBody=json.dumps(command))
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        response = sqs("ReceiveMessage", QueueUrl=RESULTS, WaitTimeSeconds=2)
        for message in response.get("Messages", []):
            result = json.loads(message["Body"])
            if result.get("request_id") != request_id:
                continue
            if (
                result["device_id"] != DEVICE
                or result["command"] != "current_status"
                or result["success"] is not True
                or json.loads(result["detail"])["disk_capacity_bytes"] <= 0
            ):
                raise RuntimeError("Invalid current_status response")
            sqs(
                "DeleteMessage",
                QueueUrl=RESULTS,
                ReceiptHandle=message["ReceiptHandle"],
            )
            print(f"Installed Agent returned current_status for {request_id}")
            return
    raise TimeoutError("Installed Agent did not return current_status")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--prepare", type=Path)
    args = parser.parse_args()
    if args.prepare:
        prepare(args.prepare)
    else:
        check_status()
