import json
import itertools
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import tempfile
import threading
import time

from storage import APIError
from parent_exec import guarded


class Parser:
    """One ARQ process for the master. Requests share only its input/output lock."""
    def __init__(self):
        self.process = None
        self.lock = threading.Lock()

    def parse(self, text):
        with self.lock:
            if self.process is None or self.process.poll() is not None:
                self.process = subprocess.Popen([os.environ["PSPARQL_JAVA"], "-cp",
                    os.environ["PSPARQL_PARSER_CP"], "QueryParser"], stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE, encoding="utf-8")
            try:
                self.process.stdin.write(json.dumps(text) + "\n")
                self.process.stdin.flush()
                reply = json.loads(self.process.stdout.readline())
            except (ValueError, OSError) as exc:
                self._close()
                raise APIError(503, "PARSER_UNAVAILABLE", "SPARQL parser stopped") from exc
            if "code" in reply:
                raise APIError(400 if reply["code"] == "INVALID_SPARQL" else 422, reply["code"], reply["message"])
            if not {"patterns", "columns", "count_star", "distinct", "offset", "limit"} <= reply.keys():
                self._close()
                raise APIError(503, "PARSER_UNAVAILABLE", "Rebuild QueryParser for SELECT projections")
            return reply

    def _close(self):
        if self.process:
            self.process.terminate()
            self.process.wait()
            self.process.stdin.close()
            self.process.stdout.close()
            self.process = None

    def close(self):
        with self.lock:
            self._close()


def signature(patterns):
    # Only the small registered templates require variable-renaming invariance.
    if len(patterns) > 7:
        return None
    variables = sorted({v for row in patterns for v in row if v.startswith("?")})
    if len(variables) > 6:
        return None
    forms = []
    for names in itertools.permutations("?" + str(i) for i in range(len(variables))):
        mapping = dict(zip(variables, names))
        forms.append(tuple(sorted(tuple(mapping.get(x, x) for x in row) for row in patterns)))
    return min(forms)


def load_profiles(parser):
    registry = {}
    yago = Path(__file__).resolve().parents[1] / "benchmarks/queries/yago2"
    for number, name in [(i, f"{i}.rq") for i in range(1,5)] + [(4, "variants/q4-reciprocal.rq")]:
        parsed = parser.parse((yago/name).read_text(encoding="utf-8"))
        registry[signature(parsed["patterns"])] = f"YAGO_Q{number}"
    # RDF names for this repository's seven LUBM registrations (including its short Q3).
    lubm = [
        "?d type Department; ?u type University; ?x type GraduateStudent; ?d subOrganizationOf ?u; ?x memberOf ?d; ?x undergraduateDegreeFrom ?u",
        "?x type Course; ?x name ?n",
        "?x type UndergraduateStudent; ?x undergraduateDegreeFrom ?u; ?u type University",
        "?x type FullProfessor; ?x worksFor D0; ?x name ?n; ?x emailAddress ?e; ?x telephone ?t",
        "?x type ResearchGroup; ?x subOrganizationOf D0",
        "?x type FullProfessor; ?x worksFor ?d; ?d type Department; ?d subOrganizationOf U0",
        "?x type UndergraduateStudent; ?z type FullProfessor; ?y type Course; ?x advisor ?z; ?x takesCourse ?y; ?z teacherOf ?y",
    ]
    fixed = {"type":"<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>",
             "D0":"<http://www.Department0.University0.edu>", "U0":"<http://www.University0.edu>"}
    for namespace in ("http://swat.cse.lehigh.edu/onto/univ-bench.owl#", "http://www.lehigh.edu/~zhp2/2004/0401/univ-bench.owl#"):
        for i, text in enumerate(lubm, 1):
            triples = [[v if v.startswith("?") else fixed.get(v, "<"+namespace+v+">")
                        for v in row.split()] for row in text.split(";")]
            registry[signature(triples)] = f"LUBM_Q{i}"
    return registry


class Engine:
    def __init__(self, graph, log, layout=None):
        self.graph, self.log = graph, log
        self.layout = layout
        self.execution = None
        self.proc = self.sock = self.reader = None
        self.cancel = threading.Event()
        self.serial = threading.Lock()

    def alive(self):
        return self.proc is not None and self.proc.poll() is None and not self.cancel.is_set()

    def start(self):
        with tempfile.TemporaryDirectory(prefix="psparql-ipc-", dir="/tmp") as tmp:
            self.launch(Path(tmp))

    def launch(self, tmp):
        launch = [os.environ.get("PSPARQL_MPIEXEC", "mpiexec"), "-genv", "PSPARQL_REPORT_EXECUTION", "1"]
        hosts = os.environ.get("PSPARQL_HOSTS")
        ranks, threads = os.environ["PSPARQL_RANKS"], os.environ["PSPARQL_THREADS"]
        if self.layout is not None:
            hosts = tmp / "hosts"
            hosts.write_text("".join(item["host"] + "\n" for item in self.layout))
            ranks = str(len(self.layout))
            thread_list = ",".join(str(item["threads"]) for item in self.layout)
            launch += ["-ppn", "1", "-genv", "PSPARQL_THREADS_BY_RANK", thread_list]
        if hosts:
            launch += ["-f", str(hosts)]
        if os.environ.get("PSPARQL_FS") == "hdfs":
            for variable in ("PSPARQL_HDFS_URI", "HADOOP_HOME", "HADOOP_CONF_DIR", "JAVA_HOME",
                             "MPICH_HOME", "CLASSPATH", "LD_LIBRARY_PATH", "LIBHDFS_OPTS"):
                if variable in os.environ:
                    launch += ["-genv", variable, os.environ[variable]]
        launch += ["-n", ranks, "-wdir", "/tmp", os.environ["PSPARQL_RUNNER"], "--serve", self.graph, threads]
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            path = str(tmp / "engine.sock")
            listener.bind(path)
            listener.listen(1)
            listener.settimeout(0.3)
            if self.cancel.is_set():
                raise APIError(503, "ENGINE_UNAVAILABLE", "Service is stopping")
            with self.log.open("ab") as log:
                self.proc = subprocess.Popen(guarded(launch + [path], self.log.parent.parent / "engine.lock"),
                                             stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                             cwd="/tmp", start_new_session=True)
            deadline = time.monotonic() + float(os.environ.get("PSPARQL_LOAD_TIMEOUT", "3600"))
            try:
                while self.alive() and time.monotonic() < deadline:
                    try:
                        self.sock, _ = listener.accept()
                        break
                    except socket.timeout:
                        continue
                if not self.sock:
                    raise OSError("rank 0 did not connect")
                self.sock.settimeout(max(0.1, deadline - time.monotonic()))
                self.reader = self.sock.makefile("rb")
                self.confirm_execution(self.reader.readline(65536), int(ranks))
                self.sock.settimeout(None)
            except OSError as exc:
                self.close(force=True)
                raise APIError(503, "ENGINE_UNAVAILABLE", f"MPI load failed ({exc}). See {self.log}") from exc

    def confirm_execution(self, report, ranks):
        if report == b"READY\n" and self.layout is None:
            return  # An older custom runner can still use the original launch configuration.
        if not report.startswith(b"READY ") or not report.endswith(b"\n"):
            raise OSError("missing MPI ready acknowledgement")
        try:
            layout = [{"host": host, "threads": int(threads)} for host, threads in
                      (item.rsplit("=", 1) for item in report[6:].decode("ascii").split())]
        except (UnicodeError, ValueError) as exc:
            raise OSError("invalid MPI execution report") from exc
        if len(layout) != ranks or any(item["threads"] < 1 for item in layout):
            raise OSError("unexpected MPI rank or thread count")
        nodes = len({item["host"] for item in layout})
        if self.layout is not None:
            if nodes != ranks or [item["threads"] for item in layout] != [item["threads"] for item in self.layout]:
                raise OSError("MPI did not apply the requested node and thread layout")
        self.execution = {"nodes": nodes, "ranks": ranks, "placement": layout}

    def execute(self, triples, key, selection=None, consume=None):
        """Read one complete native response while the caller holds serial."""
        if not self.alive():
            raise APIError(503, "ENGINE_UNAVAILABLE", "MPI session is unavailable")
        if selection is None:
            wire = f"QUERY {key} {len(triples)}\n"
        else:
            columns, distinct, offset, limit = selection
            wire = (f"SELECT {key} {len(triples)} {len(columns)} {int(distinct)} {offset} "
                    f"{'*' if limit is None else limit} {int(consume is not None)}\n")
        wire += "".join(f"{s} {p} {o}\n" for s, p, o in triples)
        if selection is not None:
            wire += "".join(f"{role}\n" for role in columns)
        sink_error = None
        try:
            self.sock.sendall(wire.encode("ascii"))
            line = self.reader.readline(1024).decode("ascii").strip()
            if line.startswith("ERROR "):
                code = line.split()[1]
                raise APIError(422 if code == "UNSUPPORTED_QUERY" else 500, code, "Query execution failed")
            expected = "ROWS" if consume is not None else "RESULT"
            match = re.fullmatch(expected + r" ([0-9]+) (family|calibrated|general) ([\w-]+)(?: ([\w-]+))?", line)
            if not match:
                raise OSError("incomplete MPI reply")
            n, source, mode, profile = match.groups()
            plan = {"source": source, "mode": mode}
            if source != "general" and profile and profile != "-":
                plan["profile"] = profile
            if consume is not None:
                width = len(columns)
                batch_size = max(1, min(1024, 8192 // max(1, width)))
                remaining = int(n)
                while remaining:
                    rows = []
                    for _ in range(min(remaining, batch_size)):
                        raw = self.reader.readline(12 * width + 2)
                        if not raw.endswith(b"\n"):
                            raise OSError("incomplete native binding")
                        row = tuple(map(int, raw.split()))
                        if len(row) != width or any(i < -1 or i > 2147483647 for i in row):
                            raise OSError("invalid native binding")
                        rows.append(row)
                    remaining -= len(rows)
                    if sink_error is None:
                        try:
                            consume(rows)
                        except Exception as exc:
                            # Drain the frame before another query uses the same socket.
                            sink_error = exc
                if self.reader.readline(64) != b"END\n":
                    raise OSError("missing native result trailer")
        except (OSError, UnicodeError, ValueError) as exc:
            self.close(force=True)
            raise APIError(503, "ENGINE_UNAVAILABLE", f"MPI connection lost. See {self.log}") from exc
        if sink_error is not None:
            raise sink_error
        return n, plan

    def close(self, force=False):
        self.cancel.set()
        sock = self.sock
        if sock is not None:
            try:
                if not force:
                    sock.sendall(b"QUIT\n")
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()
        if self.reader:
            self.reader.close()
        proc = self.proc
        if proc and proc.poll() is None:
            try:
                proc.wait(timeout=0 if force else 3)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                    proc.wait(timeout=4)
                except ProcessLookupError:
                    pass
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
