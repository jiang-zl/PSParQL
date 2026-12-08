"""Select MPI hosts and compute-thread counts for a resident database."""
import os
import re
from pathlib import Path

from storage import APIError

MAX_NODES = 12
HOST = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")


class Cluster:
    def __init__(self):
        self.default_ranks = int(os.environ.get("PSPARQL_RANKS", "1"))
        self.default_threads = int(os.environ.get("PSPARQL_THREADS", "4"))
        self.thread_limit = int(os.environ.get("PSPARQL_MAX_THREADS_PER_NODE", str(self.default_threads)))
        if self.thread_limit < self.default_threads or self.default_threads < 1:
            raise ValueError("PSPARQL_MAX_THREADS_PER_NODE must cover the default thread count")
        self.hosts = []
        hostfile = os.environ.get("PSPARQL_HOSTS")
        if hostfile:
            for line in Path(hostfile).read_text().splitlines():
                fields = line.split("#", 1)[0].split()
                if fields:
                    host = fields[0].split(":", 1)[0]
                    if HOST.fullmatch(host) and host not in self.hosts:
                        self.hosts.append(host)
        else:
            self.hosts.append("localhost")
        self.hosts = self.hosts[:MAX_NODES]

    def settings(self):
        return {
            "hosts": self.hosts, "max_nodes": len(self.hosts), "max_threads_per_node": self.thread_limit,
            "default_nodes": min(self.default_ranks, len(self.hosts)), "default_threads_per_node": self.default_threads,
        }

    def selection(self, spec):
        if (not isinstance(spec, dict) or spec.keys() - {"nodes", "threads_per_node", "overrides"}
                or not {"nodes", "threads_per_node"} <= spec.keys()):
            raise APIError(400, "INVALID_EXECUTION", "Provide nodes and threads_per_node.")
        nodes, threads = spec["nodes"], spec["threads_per_node"]
        if type(nodes) is not int or not 1 <= nodes <= len(self.hosts):
            raise APIError(400, "INVALID_EXECUTION", f"Select 1 to {len(self.hosts)} nodes.")
        selected = self.hosts[:nodes]
        overrides = spec.get("overrides", {})
        if not isinstance(overrides, dict) or overrides.keys() - set(selected):
            raise APIError(400, "INVALID_EXECUTION", "Thread overrides must refer to selected nodes.")
        if any(type(t) is not int or not 1 <= t <= self.thread_limit for t in [threads, *overrides.values()]):
            raise APIError(400, "INVALID_EXECUTION", f"Select 1 to {self.thread_limit} compute threads per node.")
        return [{"host": host, "threads": overrides.get(host, threads)} for host in selected]

    def restore(self, layout):
        # Keep the stored host allocation when restarting a published version.
        if layout is None:
            return None
        hosts = [item["host"] for item in layout]
        if (not hosts or hosts[0] != self.hosts[0] or len(hosts) != len(set(hosts))
                or set(hosts) - set(self.hosts)
                or any(not 1 <= item["threads"] <= self.thread_limit for item in layout)):
            raise APIError(409, "EXECUTION_UNAVAILABLE", "The saved execution settings are outside the cluster limits.")
        return layout
