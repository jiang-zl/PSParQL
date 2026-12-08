"""Immutable demo snapshots. RDF tokenization and normalization belong to data_proc."""
import functools
import getpass
import hashlib
import itertools
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import tempfile
from urllib.parse import unquote, urlsplit
from parent_exec import guarded


class APIError(Exception):
    def __init__(self, status, code, message):
        super().__init__(message)
        self.status, self.code = status, code

    def payload(self):
        return {"code": self.code, "message": str(self)}


def stream_digest(stream):
    h = hashlib.sha256()
    for block in iter(lambda: stream.read(1 << 20), b""):
        h.update(block)
    return h.hexdigest()


def digest(path):
    with path.open("rb") as stream:
        return stream_digest(stream)


def readonly(path):
    db = sqlite3.connect(path.resolve().as_uri() + "?mode=ro&immutable=1", uri=True)
    db.execute("PRAGMA trusted_schema=OFF")
    return db


def beneath(path, parent):
    return path == parent or parent in path.parents


class Storage:
    def __init__(self, state):
        self.base = state / "snapshots"
        self.base.mkdir(exist_ok=True)
        self.local = os.environ.get("PSPARQL_FS", "hdfs") == "local"
        self.imports = Path(os.environ.get("PSPARQL_IMPORT_ROOT", state / "imports")).resolve()
        self.hdfs = os.environ.get("PSPARQL_HDFS", "hdfs")
        self.endpoint = os.environ.get("PSPARQL_HDFS_URI", "")
        user = os.environ.get("HADOOP_USER_NAME") or getpass.getuser()
        self.root = os.environ.get("PSPARQL_HDFS_ROOT", f"/user/{user}/psparql-http").rstrip("/")
        self.converter = os.environ["PSPARQL_CONVERTER"]
        self.reserve_bytes = int(os.environ.get("PSPARQL_DISK_RESERVE_BYTES", str(1 << 30)))
        self.replication = int(os.environ.get("PSPARQL_HDFS_REPLICATION", "3"))
        if self.reserve_bytes < 0 or self.replication < 1:
            raise ValueError("Invalid disk reserve or HDFS replication setting")
        if not self.local and (not self.root.startswith("/") or ".." in Path(self.root).parts):
            raise ValueError("PSPARQL_HDFS_ROOT must be an absolute HDFS directory")

    def source(self, source):
        if not isinstance(source, dict) or set(source) != {"format", "uri"} or source["format"] not in (
                "ntriples", "psparql_snapshot") or not isinstance(source["uri"], str):
            raise APIError(400, "INVALID_SOURCE", "Expected a format and a source URI")
        try:
            uri = urlsplit(source["uri"])
        except ValueError:
            raise APIError(400, "INVALID_SOURCE", "Invalid source URI")
        path = unquote(uri.path)
        if (not path.startswith("/") or ".." in Path(path).parts or uri.query or uri.fragment or
                any(ord(c) < 32 for c in path) or any(c in path for c in "*?[]{}")):
            raise APIError(400, "INVALID_SOURCE", "Expected an absolute, literal source path")
        if self.local:
            if uri.scheme != "file" or uri.netloc:
                raise APIError(400, "INVALID_SOURCE", "Local mode requires file:///path")
            p = Path(path).resolve()
            internal = source["format"] == "psparql_snapshot" and beneath(p, self.base)
            if not internal and not beneath(p, self.imports):
                raise APIError(400, "INVALID_SOURCE", "Source is outside PSPARQL_IMPORT_ROOT")
            return p
        if uri.scheme != "hdfs" or uri.netloc not in ("", urlsplit(self.endpoint).netloc):
            raise APIError(400, "INVALID_SOURCE", "Source must use the configured HDFS nameservice")
        return path

    def dfs(self, *args, output=False):
        proc = subprocess.run(guarded([self.hdfs, "dfs", "-fs", self.endpoint, *map(str, args)]),
                              stdout=subprocess.PIPE if output else subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True)
        if proc.returncode:
            raise APIError(500, "HDFS_ERROR", proc.stderr.strip()[-800:] or "HDFS operation failed")
        return proc.stdout

    def source_stamp(self, src):
        listing = self.dfs("-ls", "-R", src, output=True)
        files = sorted(line.split(None, 7)[7] for line in listing.splitlines() if line.startswith("-"))
        checks = []
        for i in range(0, len(files), 64):
            checks.append(self.dfs("-checksum", *files[i:i+64], output=True))
        return listing, checks

    def disk_space(self, required=0):
        usable = max(0, shutil.disk_usage(self.base).free - self.reserve_bytes)
        if required > usable or usable == 0:
            raise APIError(507, "LOCAL_STORAGE_FULL", "The server has insufficient staging space. Free storage and retry.")
        return usable

    @staticmethod
    def folder_size(folder):
        return sum(p.stat().st_size for p in folder.rglob("*") if p.is_file())

    def snapshot_size(self, database, version):
        folder, remote = self.location(database, version)
        if self.local:
            return self.folder_size(folder)
        return int(self.dfs("-du", "-s", remote, output=True).split()[0])

    def location(self, database, version):
        folder = self.base / database / version
        return folder, str(folder) if self.local else f"{self.root}/{database}/{version}"

    def manifest_uri(self, database, version):
        folder, remote = self.location(database, version)
        return (folder / "manifest.json").as_uri() if self.local else "hdfs://" + remote + "/manifest.json"

    def verify_version(self, database, version, expected):
        folder, remote = self.location(database, version)
        folder.parent.mkdir(exist_ok=True, parents=True)
        for orphan in folder.parent.glob(".verify-" + version + "-*"):
            if orphan.is_dir():
                shutil.rmtree(orphan)
        with tempfile.TemporaryDirectory(prefix=".verify-" + version + "-", dir=folder.parent) as tmp:
            published = folder
            if not self.local:
                published = Path(tmp) / "recovered"
                self.dfs("-get", remote, published)
            manifest = self.read_manifest(published)
            if digest(published / "manifest.json") != expected:
                raise APIError(422, "SNAPSHOT_MISMATCH", "Manifest differs from the published version")
            declared = {m["file"] for m in manifest["graph"]}
            entries = {str(p.relative_to(published)) for p in (published / "graph").iterdir()}
            if entries != declared:
                raise APIError(422, "SNAPSHOT_MISMATCH", "Graph shard inventory changed")
            for member in [manifest["dictionary"]] + manifest["graph"]:
                path = published / member["file"]
                if path.is_symlink() or not path.is_file() or digest(path) != member["sha256"]:
                    raise APIError(422, "SNAPSHOT_MISMATCH", "Published snapshot checksum changed")
            size = self.folder_size(published)
            if not self.local:
                folder.mkdir(exist_ok=True)
                for member in ("terms.sqlite", "manifest.json"):
                    (published / member).replace(folder / member)
            return size

    def build(self, database, version, source, phase, admit, upload=None):
        folder, remote = self.location(database, version)
        folder.parent.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".build-" + version + "-", dir=folder.parent) as temp:
            work = Path(temp)
            out = work / "snapshot"
            out.mkdir()
            self.disk_space()
            src = upload if upload is not None else self.source(source)
            if source["format"] == "ntriples":
                phase("encoding")
                download = not self.local and upload is None
                if download:
                    hdfs_source = src
                    before = self.source_stamp(hdfs_source)
                    self.disk_space(sum(int(line.split(None, 7)[4]) for line in before[0].splitlines()
                                        if line.startswith("-")))
                    self.dfs("-get", src, work / "input")
                    src = work / "input"
                self.encode(src, work, out, uploaded=upload is not None)
                if download and self.source_stamp(hdfs_source) != before:
                    raise APIError(409, "SOURCE_CHANGED", "HDFS source changed during import")
                phase("validating")
            else:
                phase("validating")
                if self.local:
                    if not src.is_file():
                        raise APIError(422, "INVALID_SNAPSHOT", "Manifest not found")
                    shutil.copyfile(src, out / "manifest.json")
                else:
                    self.dfs("-get", src, out / "manifest.json")
                manifest = self.read_manifest(out)
                (out / "graph").mkdir()
                for item in [manifest["dictionary"]] + manifest["graph"]:
                    name = item["file"]
                    if self.local:
                        origin = (src.parent / name).resolve()
                        if not beneath(origin, src.parent.resolve()):
                            raise APIError(422, "INVALID_SNAPSHOT", "Invalid snapshot member")
                        shutil.copyfile(origin, out / name)
                    else:
                        self.dfs("-get", str(Path(src).parent / name), out / name)
                    if digest(out / name) != item["sha256"]:
                        raise APIError(422, "SNAPSHOT_MISMATCH", f"Checksum mismatch in {name}")
                self.check_ids(out, manifest)
            self.read_manifest(out)
            size = self.folder_size(out)
            self.disk_space()
            admit(size)
            if not self.local:
                available = int(self.dfs("-df", "/", output=True).splitlines()[-1].split()[3])
                if available < size * self.replication:
                    raise APIError(507, "HDFS_STORAGE_FULL", "HDFS has insufficient space for this snapshot.")
                self.dfs("-mkdir", "-p", str(Path(remote).parent))
                staging = remote + ".building"
                self.dfs("-put", out, staging)
                self.dfs("-mv", staging, remote)
                shutil.rmtree(out / "graph")
            out.rename(folder)
        return folder, size

    def discard_candidate(self, name, version, keep_log=True):
        # Only server-issued UUIDs recorded in the catalog are passed here.
        if not re.fullmatch("v_[0-9a-f]{32}", version):
            raise ValueError("Invalid candidate ID")
        folder, remote = self.location(name, version)
        if not self.local:
            self.dfs("-rm", "-r", "-f", "-skipTrash", remote + ".building", remote)
        if keep_log and (folder / "mpi.log").is_file():
            (folder / "mpi.log").replace(folder.parent / (version + ".failed.log"))
        for stage in [folder, *folder.parent.glob(".build-" + version + "-*")]:
            if stage.is_dir():
                shutil.rmtree(stage)

    @staticmethod
    def read_manifest(folder):
        try:
            m = json.loads((folder / "manifest.json").read_text(encoding="utf-8"))
            valid = (m["format_version"] == 1 and m["codec"] == "raptor2-nt-v1" and
                            m["dictionary"]["file"] == "terms.sqlite" and isinstance(m["graph"], list) and
                            bool(m["graph"]) and type(m["triples"]) is int and m["triples"] >= 0)
            paths = [i["file"] for i in m["graph"]]
            if (not valid or len(paths) != len(set(paths)) or
                    not all(re.fullmatch(r"graph/part-[0-9]+\.adj", p) for p in paths) or
                    not all(re.fullmatch("[a-f0-9]{64}", i["sha256"]) for i in [m["dictionary"]] + m["graph"])):
                raise ValueError()
            return m
        except (ValueError, KeyError, TypeError, OSError):
            raise APIError(422, "INVALID_SNAPSHOT", "Invalid PSParQL snapshot manifest")

    def encode(self, src, work, out, uploaded=False):
        def inventory():
            paths = [src] if src.is_file() else sorted(p for p in src.rglob("*") if p.is_file()
                and not any(q.startswith((".", "_")) for q in p.relative_to(src).parts))
            stamps = {}
            for path in paths:
                st = path.stat()
                stamps[path] = (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)
            return stamps
        files = inventory()
        if not files:
            raise APIError(422, "INVALID_SOURCE", "No N-Triples input file")
        terms = sqlite3.connect(str(out / "terms.sqlite"))
        edges = sqlite3.connect(str(work / "sort.sqlite"))
        try:
            terms.execute("CREATE TABLE terms(ns INTEGER,id INTEGER,term TEXT NOT NULL, PRIMARY KEY(ns,id),"
                          " UNIQUE(ns,term)) WITHOUT ROWID")
            edges.execute("CREATE TABLE edges(s INTEGER,o INTEGER,p INTEGER,PRIMARY KEY(s,o,p)) WITHOUT ROWID")
            # These are unpublished build files. A failed import discards the entire staging directory.
            for db in (terms, edges):
                db.execute("PRAGMA journal_mode=OFF")
                db.execute("PRAGMA synchronous=OFF")
            next_id = [1, 1]

            @functools.lru_cache(maxsize=131072)
            def intern(ns, token):
                row = terms.execute("SELECT id FROM terms WHERE ns=? AND term=?", (ns, token)).fetchone()
                if row:
                    return row[0]
                i = next_id[ns]
                if i > 2147483647:
                    raise APIError(422, "ID_OVERFLOW", "RDF dictionary exceeds int32")
                terms.execute("INSERT INTO terms VALUES(?,?,?)", (ns, i, token))
                next_id[ns] += 1
                return i

            for scope, path in enumerate(files):
                if self.local and not uploaded and not beneath(path.resolve(), self.imports):
                    raise APIError(400, "INVALID_SOURCE", "Input member is outside the import directory")
                before = path.stat()
                def scoped(t):
                    return f"_:d{scope}_{t[2:]}" if t.startswith("_:") else t
                with path.open("rb") as raw, tempfile.TemporaryFile() as errors:
                    proc = subprocess.Popen(guarded([self.converter, "--terms", "data"]), stdin=raw,
                                            stdout=subprocess.PIPE, stderr=errors)
                    try:
                        batch = []
                        for line in proc.stdout:
                            s, p, o = line.decode("utf-8").rstrip("\n").split("\t")
                            batch.append((intern(0, scoped(s)), intern(0, scoped(o)), intern(1, p)))
                            if len(batch) == 8192:
                                self.disk_space()
                                edges.executemany("INSERT OR IGNORE INTO edges VALUES(?,?,?)", batch)
                                batch.clear()
                        edges.executemany("INSERT OR IGNORE INTO edges VALUES(?,?,?)", batch)
                        if proc.wait():
                            errors.seek(0)
                            raise APIError(422, "INVALID_RDF", f"{path.name}: {errors.read(1200).decode(errors='replace')}")
                    finally:
                        proc.stdout.close()
                        if proc.poll() is None:
                            proc.kill()
                        proc.wait()
                after = path.stat()
                if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
                    raise APIError(409, "SOURCE_CHANGED", "Input changed during import")
            if inventory() != files:
                raise APIError(409, "SOURCE_CHANGED", "Source file inventory changed during import")
            terms.commit()
            edges.commit()
            graph = out / "graph"
            graph.mkdir()
            count = 0
            index = 0
            stream = (graph / "part-00000.adj").open("wb")
            try:
                for s, group in itertools.groupby(edges.execute("SELECT s,o,p FROM edges ORDER BY s,o,p"), lambda e: e[0]):
                    while True:
                        piece = list(itertools.islice(group, 2048))
                        if not piece:
                            break
                        if stream.tell() >= 64 * 1024 * 1024:
                            self.disk_space()
                            stream.close()
                            index += 1
                            stream = (graph / f"part-{index:05d}.adj").open("wb")
                        line = f"{s} {s}\t" + " ".join(f"{o} {o} {p}" for _, o, p in piece) + "\n"
                        stream.write(line.encode("ascii"))
                        count += len(piece)
            finally:
                stream.close()
        finally:
            terms.close()
            edges.close()
        def item(path):
            return {"file": str(path.relative_to(out)), "sha256": digest(path)}
        manifest = {"format_version": 1, "codec": "raptor2-nt-v1", "triples": count,
                    "dictionary": item(out / "terms.sqlite"), "graph": [item(p) for p in sorted(graph.iterdir())]}
        (out / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    @staticmethod
    def check_ids(out, manifest):
        db = readonly(out / "terms.sqlite")
        unique_edges = sqlite3.connect("")  # Disk-backed deduplication across legacy shards.
        try:
            table = db.execute("SELECT type,sql FROM sqlite_master WHERE name='terms'").fetchone()
            if not table or table[0] != "table" or "VIRTUAL TABLE" in table[1].upper():
                raise ValueError("Missing dictionary table")
            columns = {c[1]: c[2].upper() for c in db.execute("PRAGMA table_info(terms)")}
            keys = set()
            for index in db.execute("PRAGMA index_list(terms)"):
                if index[2] and not index[4]:
                    name = index[1].replace('"', '""')
                    indexed = [c for c in db.execute(f'PRAGMA index_xinfo("{name}")') if c[5]]
                    if all(c[4] == "BINARY" for c in indexed):
                        keys.add(tuple(c[2] for c in indexed))
            if (columns != {"ns":"INTEGER","id":"INTEGER","term":"TEXT"} or
                    not {("ns","id"),("ns","term")} <= keys):
                raise ValueError("Dictionary requires unique (ns,id) and (ns,term) indexes")
            if db.execute("""SELECT 1 FROM terms WHERE typeof(ns)!='integer' OR ns NOT IN (0,1)
                          OR typeof(id)!='integer' OR id NOT BETWEEN 0 AND 2147483647
                          OR typeof(term)!='text' OR length(term)=0 LIMIT 1""").fetchone():
                raise ValueError("Invalid dictionary row")
            if db.execute("PRAGMA quick_check").fetchone() != ("ok",):
                raise ValueError("Dictionary integrity check failed")
            unique_edges.execute("CREATE TABLE e(s,o,p,PRIMARY KEY(s,o,p)) WITHOUT ROWID")
            @functools.lru_cache(maxsize=65536)
            def check(ns, i):
                if not 0 <= i <= 2147483647 or not db.execute(
                        "SELECT 1 FROM terms WHERE ns=? AND id=?", (ns, i)).fetchone():
                    raise ValueError("Unmapped ID")
            for member in manifest["graph"]:
                with (out / member["file"]).open(encoding="ascii") as f:
                    for line in f:
                        v = list(map(int, line.split()))
                        if len(v) < 2 or (len(v)-2) % 3 or v[0] != v[1]:
                            raise ValueError("Invalid adjacency")
                        check(0, v[0])
                        batch = []
                        for o, label, p in zip(v[2::3], v[3::3], v[4::3]):
                            if o != label:
                                raise ValueError("Invalid RDF label")
                            check(0, o)
                            check(1, p)
                            batch.append((v[0],o,p))
                        unique_edges.executemany("INSERT OR IGNORE INTO e VALUES(?,?,?)",batch)
            if unique_edges.execute("SELECT count(*) FROM e").fetchone()[0] != manifest["triples"]:
                raise ValueError("Triple count mismatch")
        except (ValueError, sqlite3.Error) as exc:
            raise APIError(422, "SNAPSHOT_MISMATCH", str(exc))
        finally:
            unique_edges.close()
            db.close()

    def encode_query(self, database, version, patterns, projection):
        raw = "".join(" ".join(row) + " .\n" for row in patterns)
        result = subprocess.run([self.converter, "--terms", "query"], input=raw, capture_output=True,
                                encoding="utf-8", timeout=30)
        if result.returncode:
            raise APIError(422, "INVALID_RDF_TERM", result.stderr.strip()[-800:])
        db = readonly(self.location(database, version)[0] / "terms.sqlite")
        try:
            variables, triples = {}, []
            for line in result.stdout.rstrip("\n").split("\n"):
                values = []
                for pos, token in enumerate(line.split("\t")):
                    if token.startswith("?"):
                        values.append(variables.setdefault(token, -1-len(variables)))
                    else:
                        row = db.execute("SELECT id FROM terms WHERE ns=? AND term=? COLLATE BINARY", (int(pos == 1), token)).fetchone()
                        if not row:
                            return None, []
                        values.append(row[0])
                triples.append(tuple(values))
            return triples, [variables.get(role, 0) for role in projection]
        finally:
            db.close()
