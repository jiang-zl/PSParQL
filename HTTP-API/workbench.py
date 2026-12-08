"""Shared workbench state. The engine catalog owns published graphs and results."""
import json
import logging
import os
import re
import shutil
import socket
import threading
import time
from uuid import uuid4

from storage import APIError

HISTORY_LIMIT = 20
UPLOAD_AGE = 3600
UPLOAD_TOKEN = re.compile(r"up_[a-f0-9]{32}")


class Workbench:
    def __init__(self, state, catalog, cv, storage):
        self.catalog, self.cv, self.storage = catalog, cv, storage
        self.graph_quota = int(os.environ.get("PSPARQL_GRAPH_QUOTA_BYTES", str(128 << 30)))
        self.upload_limit = int(os.environ.get("PSPARQL_UPLOAD_LIMIT_BYTES", str(256 << 20)))
        if self.graph_quota < 1 or self.upload_limit < 1:
            raise ValueError("Graph quota and upload limit must be positive")
        self.pinned = {name.strip() for name in os.environ.get("PSPARQL_PINNED_DATABASES", "lubm100m,yago2").split(",")}
        self.uploads = state / "uploads"
        self.uploads.mkdir(exist_ok=True)
        self.upload_lock = threading.Lock()
        self.reservations = 0
        self.claimed = set()
        self.catalog.executescript("""
            CREATE TABLE IF NOT EXISTS snapshot_properties(
                db TEXT, version TEXT, size_bytes INTEGER, placement TEXT,
                PRIMARY KEY(db,version));
            CREATE TABLE IF NOT EXISTS database_activity(db TEXT PRIMARY KEY, last_used REAL NOT NULL);
            CREATE TABLE IF NOT EXISTS retired_snapshots(db TEXT, version TEXT, PRIMARY KEY(db,version));
            CREATE TABLE IF NOT EXISTS paused_graphs(db TEXT PRIMARY KEY);
            CREATE TABLE IF NOT EXISTS removed_graphs(db TEXT PRIMARY KEY);
            CREATE TABLE IF NOT EXISTS query_history(
                sequence INTEGER PRIMARY KEY, query_id TEXT UNIQUE NOT NULL, completed REAL NOT NULL, label TEXT);
        """)

    def upload(self, stream, size):
        if not 0 < size <= self.upload_limit:
            raise APIError(413, "UPLOAD_TOO_LARGE", f"Upload one NT file of at most {self.upload_limit} bytes.")
        with self.upload_lock:
            staged = sum(p.stat().st_size for p in self.uploads.glob("up_*.nt"))
            if self.reservations + staged + size > min(self.graph_quota, 4 * self.upload_limit):
                raise APIError(507, "UPLOAD_STORAGE_FULL", "The upload area is full. Wait for imports to finish.")
            self.storage.disk_space(size + self.reservations)
            self.reservations += size
        token = "up_" + uuid4().hex
        partial = self.uploads / (token + ".part")
        try:
            with partial.open("xb") as out:
                remaining = size
                while remaining:
                    try:
                        block = stream.read(min(remaining, 1 << 20))
                    except socket.timeout as exc:
                        raise APIError(408, "UPLOAD_TIMEOUT", "The upload timed out. Select the file and try again.") from exc
                    if not block:
                        raise APIError(400, "INCOMPLETE_UPLOAD", "The upload ended before the file was received.")
                    out.write(block)
                    remaining -= len(block)
            partial.replace(self.uploads / (token + ".nt"))
            return {"upload_id": token, "bytes": size}
        finally:
            with self.upload_lock:
                try:
                    partial.unlink(missing_ok=True)
                finally:
                    self.reservations -= size

    def claim_upload(self, source):
        token = source.get("upload_id") if isinstance(source, dict) else None
        if (not isinstance(token, str) or not UPLOAD_TOKEN.fullmatch(token)
                or set(source) != {"format", "upload_id"} or source["format"] != "ntriples"):
            raise APIError(400, "INVALID_UPLOAD", "Provide an upload_id issued for an NT file.")
        path = self.uploads / (token + ".nt")
        with self.upload_lock:
            if not path.is_file():
                raise APIError(404, "UPLOAD_NOT_FOUND", "This upload has expired or was already imported.")
            if path in self.claimed:
                raise APIError(409, "UPLOAD_IN_USE", "This file is already being imported.")
            self.claimed.add(path)
        return path

    def release_upload(self, path, keep=False):
        with self.upload_lock:
            self.claimed.discard(path)
            if not keep:
                try:
                    path.unlink(missing_ok=True)
                except OSError:
                    logging.exception("Could not remove consumed upload %s", path)

    def expire_uploads(self):
        with self.upload_lock:
            cutoff = time.time() - UPLOAD_AGE
            for path in self.uploads.glob("up_*"):
                if (path not in self.claimed and (path.suffix == ".nt" or not self.reservations)
                        and path.stat().st_mtime < cutoff):
                    path.unlink(missing_ok=True)

    def remember_size(self, name, version, size):
        self.catalog.execute("""INSERT INTO snapshot_properties(db,version,size_bytes) VALUES(?,?,?)
            ON CONFLICT(db,version) DO UPDATE SET size_bytes=excluded.size_bytes""", (name, version, size))

    def usage(self):
        row = self.catalog.execute("""SELECT COALESCE(sum(s.size_bytes),0), count(v.version)-count(s.size_bytes)
            FROM versions v LEFT JOIN snapshot_properties s ON s.db=v.db AND s.version=v.version""").fetchone()
        return dict(used_bytes=row[0], limit_bytes=self.graph_quota, unmeasured_snapshots=row[1],
                    pending_cleanup=self.catalog.execute("SELECT count(DISTINCT db) FROM retired_snapshots").fetchone()[0],
                    free_staging_bytes=max(0, shutil.disk_usage(self.storage.base).free - self.storage.reserve_bytes))

    def admit_snapshot(self, size):
        # The caller holds the import slot through publishing or failure. Old
        # snapshots are included in the quota, including those awaiting cleanup.
        with self.cv:
            missing = self.catalog.execute("""SELECT v.db,v.version FROM versions v
                LEFT JOIN snapshot_properties s ON s.db=v.db AND s.version=v.version
                WHERE s.size_bytes IS NULL AND NOT EXISTS(
                  SELECT 1 FROM retired_snapshots r WHERE r.db=v.db AND r.version=v.version)""").fetchall()
        for name, version in missing:
            measured = self.storage.snapshot_size(name, version)
            with self.cv, self.catalog:
                if self.catalog.execute("SELECT 1 FROM versions WHERE db=? AND version=?", (name, version)).fetchone():
                    self.remember_size(name, version, measured)
        with self.cv:
            usage = self.usage()
            if usage["unmeasured_snapshots"]:
                raise APIError(507, "STORAGE_BUSY", "Wait for retired snapshots to finish deleting, then retry.")
            if usage["used_bytes"] + size > self.graph_quota:
                raise APIError(507, "GRAPH_QUOTA", "The graph exceeds the snapshot quota. Free storage and retry.")

    def save_placement(self, name, version, layout):
        self.catalog.execute("""INSERT INTO snapshot_properties(db,version,placement) VALUES(?,?,?)
            ON CONFLICT(db,version) DO UPDATE SET placement=excluded.placement""",
                             (name, version, json.dumps(layout)))

    def placement(self, name, version):
        row = self.catalog.execute("SELECT placement FROM snapshot_properties WHERE db=? AND version=?",
                                   (name, version)).fetchone()
        return json.loads(row[0]) if row and row[0] is not None else None

    def touch(self, name):
        self.catalog.execute("""INSERT INTO database_activity VALUES(?,?)
            ON CONFLICT(db) DO UPDATE SET last_used=excluded.last_used""", (name, time.time()))

    def activity(self, name):
        row = self.catalog.execute("SELECT last_used FROM database_activity WHERE db=?", (name,)).fetchone()
        return row[0] if row else None

    def sizes(self):
        return {row[0]: row[1] for row in self.catalog.execute("""SELECT v.db,
            CASE WHEN count(v.version)=count(s.size_bytes) THEN sum(s.size_bytes) END
            FROM versions v LEFT JOIN snapshot_properties s ON s.db=v.db AND s.version=v.version GROUP BY v.db""")}

    def paused(self, name):
        return self.catalog.execute("SELECT 1 FROM paused_graphs WHERE db=?", (name,)).fetchone() is not None

    def removed(self, name):
        return self.catalog.execute("SELECT 1 FROM removed_graphs WHERE db=?", (name,)).fetchone() is not None

    def pause(self, name):
        self.catalog.execute("INSERT OR IGNORE INTO paused_graphs VALUES(?)", (name,))

    def activate(self, name):
        self.catalog.execute("DELETE FROM paused_graphs WHERE db=?", (name,))
        self.catalog.execute("DELETE FROM removed_graphs WHERE db=?", (name,))

    def retire(self, name):
        self.catalog.execute("INSERT OR IGNORE INTO retired_snapshots SELECT db,version FROM versions WHERE db=?", (name,))
        # Retain the database identifier and its history after the snapshots are removed.
        self.catalog.execute("DELETE FROM paused_graphs WHERE db=?", (name,))
        self.catalog.execute("INSERT OR IGNORE INTO removed_graphs VALUES(?)", (name,))

    def cleanup_retired(self):
        with self.cv:
            paths = self.catalog.execute("SELECT db,version FROM retired_snapshots").fetchall()
        for name, version in paths:
            try:
                self.storage.discard_candidate(name, version, keep_log=False)
                with self.cv, self.catalog:
                    self.catalog.execute("DELETE FROM versions WHERE db=? AND version=?", (name, version))
                    self.catalog.execute("DELETE FROM snapshot_properties WHERE db=? AND version=?", (name, version))
                    self.catalog.execute("DELETE FROM retired_snapshots WHERE db=? AND version=?", (name, version))
            except Exception:
                logging.exception("Cleaning retired graph %s/%s failed; will retry", name, version)

    def append_history(self, job_id, label):
        self.catalog.execute("INSERT INTO query_history(query_id,completed,label) VALUES(?,?,?)", (job_id, time.time(), label))
        self.catalog.execute("""DELETE FROM query_history WHERE sequence IN (
            SELECT sequence FROM query_history ORDER BY sequence DESC LIMIT -1 OFFSET ?)""", (HISTORY_LIMIT,))

    def history(self):
        rows = []
        for row in self.catalog.execute("""SELECT j.id,j.db,j.version,j.status,j.details,h.completed,h.label
            FROM query_history h JOIN jobs j ON j.id=h.query_id ORDER BY h.sequence DESC LIMIT ?""", (HISTORY_LIMIT,)):
            details = json.loads(row["details"])
            rows.append({"query_id": row["id"], "database": row["db"], "version": row["version"],
                         "status": row["status"], "label": row["label"], "completed_at": row["completed"],
                         **{k: details[k] for k in ("match_count", "timing_ms", "execution", "error", "result_mode") if k in details}})
        return {"limit": HISTORY_LIMIT, "queries": rows}
