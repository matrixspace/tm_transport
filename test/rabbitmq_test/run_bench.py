#!/usr/bin/env python3
"""Run the local broker load matrix and mixed soak; checkpoint every result."""
import argparse
import base64
import json
import os
from pathlib import Path
import subprocess
import time
import urllib.parse
import urllib.request
import uuid

AMQP_PORT = 5672
SAMPLE_INTERVAL_SECONDS = 2
WATCHDOG_GRACE_SECONDS = 45
SETTLE_DELAY_SECONDS = 2
NODE_METRICS = ("name", "mem_used", "fd_used", "sockets_used", "proc_used", "run_queue")
WORKER_ARGUMENTS = ("seconds", "bytes", "threads", "peers", "window", "rate")


class ManagementClient:
    """Keep HTTP authentication separate from the worker's AMQP guest account."""

    def __init__(self):
        username = os.environ.get("RABBITMQ_MANAGEMENT_USER", "guest")
        password = os.environ.get("RABBITMQ_MANAGEMENT_PASSWORD", "guest")
        credentials = base64.b64encode(f"{username}:{password}".encode()).decode()
        self.headers = {"Authorization": "Basic " + credentials}

    def request(self, path, method="GET"):
        request = urllib.request.Request(
            "http://127.0.0.1:15672/api/" + path,
            headers=self.headers,
            method=method,
        )
        with urllib.request.urlopen(request, timeout=5) as response:
            body = response.read()
            return json.loads(body) if body else None


def read_process_resources(pid):
    root = Path("/proc") / str(pid)
    try:
        # The command in parentheses can contain spaces; split after it first.
        stat = (root / "stat").read_text().split(") ", 1)[1].split()
        status = dict(
            line.split(":", 1)
            for line in (root / "status").read_text().splitlines()
            if ":" in line
        )
        return {
            "cpu_seconds": (int(stat[11]) + int(stat[12])) / os.sysconf("SC_CLK_TCK"),
            "rss_kib": int(status.get("VmRSS", "0 kB").split()[0]),
            "threads": int(status["Threads"]),
            "fds": len(list((root / "fd").iterdir())),
        }
    except (FileNotFoundError, ProcessLookupError):
        return None


def rabbitmq_local_ports(pid):
    """Match this process's socket inodes to TCP endpoints, excluding other users."""
    root = Path("/proc") / str(pid)
    try:
        socket_inodes = set()
        for fd in (root / "fd").iterdir():
            try:
                target = os.readlink(fd)
                if target.startswith("socket:["):
                    socket_inodes.add(target[8:-1])
            except FileNotFoundError:
                pass

        local_ports = set()
        for table in ("tcp", "tcp6"):
            for line in (root / "net" / table).read_text().splitlines()[1:]:
                fields = line.split()
                remote_port = int(fields[2].split(":")[1], 16)
                if fields[9] in socket_inodes and remote_port == AMQP_PORT:
                    local_ports.add(int(fields[1].split(":")[1], 16))
        return local_ports
    except FileNotFoundError:
        return set()


def find_broker_pids():
    pids = []
    for path in Path("/proc").glob("[0-9]*/comm"):
        try:
            if path.read_text().strip() == "beam.smp":
                pids.append(int(path.parent.name))
        except OSError:
            pass
    return pids


def configuration(mode, seconds, size, threads, peers, window, rate=0):
    return dict(
        mode=mode, seconds=seconds, bytes=size, threads=threads,
        peers=peers, window=window, rate=rate,
    )


def workload_groups(quick, duration_minutes=20):
    """Yield phase labels and configurations; only the soak runs two workers."""
    if quick:
        yield "runner-check", [
            configuration("pub", 3, 1024, 4, 4, 64),
            configuration("rpc", 3, 1024, 4, 16, 64),
        ]
        return

    # Connection teardown and statistics settling have a fixed cost per group.
    # Shorten active load periods without removing any configuration or check.
    warmup, matrix, step, soak = (2, 8, 12, 240) if duration_minutes == 10 else (5, 20, 30, 600)
    for mode in ("pub", "rpc"):
        yield "warmup", [configuration(mode, warmup, 1024, 1, 1, 1)]
    for mode in ("pub", "rpc"):
        for size in (64, 1024, 65536):
            for concurrent in (False, True):
                threads = 4 if concurrent else 1
                peers = (4 if mode == "pub" else 16) if concurrent else 1
                window = 64 if concurrent else 1
                yield "matrix", [configuration(mode, matrix, size, threads, peers, window)]
    for mode in ("pub", "rpc"):
        for rate in (1000, 10000, 0):
            peers = 4 if mode == "pub" else 16
            yield "step-saturation", [configuration(mode, step, 1024, 4, peers, 64, rate)]
    yield "mixed-soak", [
        configuration("pub", soak, 1024, 4, 4, 64),
        configuration("rpc", soak, 1024, 4, 16, 64),
    ]


class BenchmarkSuite:
    def __init__(self, binary, output, quick, duration_minutes=20):
        self.binary = binary
        self.output = Path(output)
        self.management = ManagementClient()
        self.broker_pids = find_broker_pids()
        self.report = {
            "prefix": "tmkit.bench." + uuid.uuid4().hex,
            "broker_version": self.management.request("overview")["rabbitmq_version"],
            "quick": quick,
            "duration_minutes": duration_minutes,
            "runs": [],
            "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
            "broker_pids": self.broker_pids,
        }

    def save(self):
        temporary = self.output.with_suffix(".tmp")
        temporary.write_text(json.dumps(self.report, indent=2))
        temporary.replace(self.output)

    def start_worker(self, config, label, offset):
        index = len(self.report["runs"]) + offset
        prefix = self.report["prefix"] + ".r" + str(index)
        command = [self.binary, config["mode"], prefix]
        command.extend(str(config[key]) for key in WORKER_ARGUMENTS)
        # Management channel counters can lag beyond one statistics interval
        # after a long load. Keep the full queue scope alive while they settle.
        settle_seconds = 15 if label == "mixed-soak" else 6
        command.append(str(settle_seconds))
        process = subprocess.Popen(
            command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        return {
            "config": config, "label": label, "prefix": prefix, "proc": process,
            "samples": [], "queues": set(), "start": time.monotonic(),
            "settle_seconds": settle_seconds,
        }

    def sample_workers(self, workers):
        connections = self.management.request("connections")
        channels = self.management.request("channels")
        consumers = self.management.request("consumers/%2F")
        broker = {str(pid): read_process_resources(pid) for pid in self.broker_pids}
        broker_nodes = []
        if not self.broker_pids:
            broker_nodes = [
                {key: node.get(key) for key in NODE_METRICS}
                for node in self.management.request("nodes")
            ]

        active = False
        for worker in workers:
            process = worker["proc"]
            if process.poll() is not None:
                continue
            active = True
            elapsed = time.monotonic() - worker["start"]
            if elapsed > worker["config"]["seconds"] + WATCHDOG_GRACE_SECONDS:
                process.kill()
                worker["watchdog"] = True
                continue

            ports = rabbitmq_local_ports(process.pid)
            names = {item["name"] for item in connections if item.get("peer_port") in ports}
            owned_channels = [
                item for item in channels
                if item.get("connection_details", {}).get("name") in names
            ]
            queues = {
                item["queue"]["name"] for item in consumers
                if item.get("channel_details", {}).get("connection_name") in names
            }
            worker["queues"].update(queues)
            worker["samples"].append({
                "seconds": time.monotonic() - worker["start"],
                "process": read_process_resources(process.pid),
                "broker": broker, "broker_nodes": broker_nodes,
                "connections": len(names), "channels": len(owned_channels),
                "unacked": sum(item.get("messages_unacknowledged", 0) for item in owned_channels),
                "queue_count": len(queues),
            })
        return active

    def finish_worker(self, worker, all_queues):
        process = worker.pop("proc")
        stdout, stderr = process.communicate(timeout=5)
        worker["exit"] = process.returncode
        worker["stderr"] = stderr
        worker["wall_seconds"] = time.monotonic() - worker.pop("start")
        try:
            worker["result"] = json.loads(stdout)
        except ValueError:
            worker["stdout"] = stdout

        rpc_queue = worker["prefix"] + ".rpc"
        temporary_queues = worker["queues"] - {rpc_queue}
        worker["leaked_queues"] = sorted(temporary_queues & all_queues)
        # Logical RPC clients share a request queue and a reply queue.
        config = worker["config"]
        expected_queues = 2 if config["mode"] == "rpc" else config["peers"]
        worker["scope_observed"] = len(worker["queues"]) >= expected_queues
        worker["queues"] = sorted(worker["queues"])
        settled_samples = [
            sample for sample in worker["samples"]
            if sample["seconds"] >= config["seconds"] + SETTLE_DELAY_SECONDS
            and sample["queue_count"] >= expected_queues
        ]
        worker["settled_scope_samples"] = len(settled_samples)
        worker["drain_unacked"] = settled_samples[-1]["unacked"] if settled_samples else None
        worker["pass"] = (
            process.returncode == 0
            and worker.get("result", {}).get("pass", False)
            and not worker["leaked_queues"]
            and worker["scope_observed"]
            and worker["drain_unacked"] == 0
        )
        if rpc_queue in all_queues:
            path = "queues/%2F/" + urllib.parse.quote(rpc_queue, safe="")
            queue = self.management.request(path)
            worker["rpc_queue_remaining_messages"] = queue.get("messages", 0)
            if queue.get("messages", 0):
                worker["pass"] = False
            self.management.request(path, "DELETE")

        self.report["runs"].append(worker)
        self.save()
        summary_keys = ("label", "config", "pass", "result", "drain_unacked", "scope_observed")
        print(json.dumps({key: worker.get(key) for key in summary_keys}), flush=True)
        return worker["pass"]

    def run_group(self, configs, label):
        workers = [self.start_worker(config, label, index) for index, config in enumerate(configs)]
        while self.sample_workers(workers):
            time.sleep(SAMPLE_INTERVAL_SECONDS)
        all_queues = {item["name"] for item in self.management.request("queues/%2F")}
        passed = True
        for worker in workers:
            # Finish every worker, including when an earlier worker failed.
            passed = self.finish_worker(worker, all_queues) and passed
        return passed

    def run(self):
        passed = True
        try:
            for label, configs in workload_groups(self.report["quick"], self.report["duration_minutes"]):
                passed = self.run_group(configs, label) and passed
            self.report["pass"] = passed
        except Exception as exception:
            self.report["pass"] = False
            self.report["error"] = str(exception)
        finally:
            self.report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
            self.save()
        return 0 if self.report["pass"] else 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--output", required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--quick", action="store_true", help="Validate runner; not the full pressure suite")
    mode.add_argument("--duration-minutes", type=int, choices=(10, 20), default=20,
                      help="Wall-time budget for the complete matrix (default: 20)")
    args = parser.parse_args()
    return BenchmarkSuite(args.binary, args.output, args.quick, args.duration_minutes).run()


if __name__ == "__main__":
    raise SystemExit(main())
