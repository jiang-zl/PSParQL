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
            return reply["patterns"]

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
        registry[signature(parser.parse((yago/name).read_text(encoding="utf-8")))] = f"YAGO_Q{number}"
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
    def __init__(self, graph, log):
        self.graph, self.log = graph, log
        self.proc = self.sock = self.reader = None
        self.cancel = threading.Event()
        self.serial = threading.Lock()

    def alive(self):
        return self.proc is not None and self.proc.poll() is None and not self.cancel.is_set()

    def start(self):
        launch = [os.environ.get("PSPARQL_MPIEXEC", "mpiexec")]
        if os.environ.get("PSPARQL_HOSTS"):
            launch += ["-f", os.environ["PSPARQL_HOSTS"]]
        if os.environ.get("PSPARQL_FS") == "hdfs":
            for variable in ("PSPARQL_HDFS_URI", "HADOOP_HOME", "HADOOP_CONF_DIR", "JAVA_HOME",
                             "MPICH_HOME", "CLASSPATH", "LD_LIBRARY_PATH", "LIBHDFS_OPTS"):
                if variable in os.environ:
                    launch += ["-genv", variable, os.environ[variable]]
        launch += ["-n", os.environ["PSPARQL_RANKS"], "-wdir", "/tmp", os.environ["PSPARQL_RUNNER"], "--serve",
                   self.graph, os.environ["PSPARQL_THREADS"]]
        with tempfile.TemporaryDirectory(prefix="psparql-ipc-", dir="/tmp") as tmp, socket.socket(
                socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            path = str(Path(tmp) / "engine.sock")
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
                if self.reader.readline(1024).strip() != b"READY":
                    raise OSError("missing MPI ready acknowledgement")
                self.sock.settimeout(None)
            except OSError as exc:
                self.close(force=True)
                raise APIError(503, "ENGINE_UNAVAILABLE", f"MPI load failed ({exc}). See {self.log}") from exc

    def count(self, triples, key):
        # The caller holds serial for the lifetime of this request.
        if not self.alive():
            raise APIError(503, "ENGINE_UNAVAILABLE", "MPI session is unavailable")
        wire = f"QUERY {key} {len(triples)}\n" + "".join(f"{s} {p} {o}\n" for s, p, o in triples)
        try:
            self.sock.sendall(wire.encode("ascii"))
            line = self.reader.readline(1024).decode("ascii").strip()
            if line.startswith("ERROR "):
                code = line.split()[1]
                raise APIError(422 if code == "UNSUPPORTED_QUERY" else 500, code, "Engine could not count this query")
            match = re.fullmatch(r"RESULT (\d+) (family|calibrated|general) ([\w-]+)(?: ([\w-]+))?", line)
            if not match:
                raise OSError("incomplete MPI reply")
            n, source, mode, profile = match.groups()
            plan = {"source": source, "mode": mode}
            if source != "general" and profile and profile != "-":
                plan["profile"] = profile
            return n, plan
        except (OSError, UnicodeError, ValueError) as exc:
            self.close(force=True)
            raise APIError(503, "ENGINE_UNAVAILABLE", f"MPI connection lost. See {self.log}") from exc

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
