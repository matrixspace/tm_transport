#!/usr/bin/env python3
"""Run the direct API smoke test against localhost and clean its named queue."""
import argparse
import json
from pathlib import Path
import subprocess
import time
import urllib.parse
import uuid

from run_bench import ManagementClient


def run_smoke_case(binary, prefix, count, publish_failure=False, ttl=False, review=False):
    started = time.monotonic()
    command = [binary, prefix] if publish_failure or ttl or review else [binary, prefix, str(count)]
    process = subprocess.run(
        command, capture_output=True, text=True, timeout=60,
    )
    return {
        "seconds": time.monotonic() - started,
        "exit": process.returncode,
        "stdout": process.stdout,
        "stderr": process.stderr,
    }


def owned_rpc_queues(prefix, publish_failure, ttl=False, review=False):
    if review:
        return {prefix + suffix + ".rpc" for suffix in (".shared", ".selfrpc", ".generation", ".failed")}
    if ttl:
        return set()
    if publish_failure:
        return {prefix + f".p{policy}.rpc" for policy in range(4)}
    return {prefix + ".rpc"}


def check_subscription_cleanup(management, prefix, publish_failure=False, ttl=False, review=False):
    named_queues = owned_rpc_queues(prefix, publish_failure, ttl, review)
    for queue in management.request("queues/%2F"):
        queue_name = queue["name"]
        path = "queues/%2F/" + urllib.parse.quote(queue_name, safe="") + "/bindings"
        belongs_to_test = any(
            binding.get("routing_key", "").startswith(prefix)
            for binding in management.request(path)
        )
        if belongs_to_test and queue_name not in named_queues:
            raise RuntimeError("subscription queue leaked")


def run(args):
    prefix = "tmkit.test." + uuid.uuid4().hex
    management = ManagementClient()
    result = {"prefix": prefix, "runs": [], "status": "blocked"}
    try:
        result["broker_version"] = management.request("overview")["rabbitmq_version"]
        deadline = time.monotonic() + (1200 if args.stress else 60)
        while True:
            case = run_smoke_case(args.binary, prefix, 10000 if args.stress else 100, args.publish_failure, args.ttl, args.review)
            result["runs"].append(case)
            if case["exit"]:
                raise RuntimeError("test binary failed")
            check_subscription_cleanup(management, prefix, args.publish_failure, args.ttl, args.review)
            if not args.stress or time.monotonic() >= deadline:
                break
        result["status"] = "passed"
    except Exception as exception:
        result["error"] = str(exception)
    finally:
        try:
            if args.ttl:
                pass  # This test uses only exclusive anonymous queues.
            elif args.publish_failure or args.review:
                owned_queues = owned_rpc_queues(prefix, args.publish_failure, review=args.review)
                for queue in management.request("queues/%2F"):
                    if queue["name"] in owned_queues:
                        path = "queues/%2F/" + urllib.parse.quote(queue["name"], safe="")
                        management.request(path, "DELETE")
            else:
                path = "queues/%2F/" + urllib.parse.quote(prefix + ".rpc", safe="")
                management.request(path, "DELETE")
        except Exception as exception:
            result["cleanup_note"] = str(exception)
        Path(args.output).write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    return 0 if result["status"] == "passed" else 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--stress", action="store_true")
    mode.add_argument("--publish-failure", action="store_true", help="Run the local publish failure injection target")
    mode.add_argument("--ttl", action="store_true", help="Run the broker queue TTL regression target")
    mode.add_argument("--review", action="store_true", help="Run deterministic code-review regression target")
    parser.add_argument("--output", default="/tmp/tmkit-rabbitmq-results.json")
    return run(parser.parse_args())


if __name__ == "__main__":
    raise SystemExit(main())
