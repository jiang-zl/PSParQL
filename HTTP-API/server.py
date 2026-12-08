#!/usr/bin/env python3
"""Small threaded HTTP front end for PSParQL. One serial MPI session per ready database."""
import hashlib
import fcntl
from contextlib import closing
import json
import logging
import os
from pathlib import Path
import re
import signal
import shutil
import sqlite3
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit
from uuid import uuid4

from cluster import Cluster
from engine import Engine, Parser, load_profiles, signature as pattern_signature
from results import ResultArray, RowDecoder, count_value, open_result
from storage import APIError, Storage, digest
from workbench import Workbench


def identifier(value):
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]{0,95}", value):
        raise APIError(400, "BAD_REQUEST", "Invalid identifier")
    return value


def fields(body, required, optional=()):
    if not isinstance(body, dict) or not set(required) <= body.keys() or body.keys() - set(required) - set(optional):
        raise APIError(400, "BAD_REQUEST", "Missing or unrecognized request fields")


def fingerprint(body):
    return hashlib.sha256(json.dumps(body, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


class Slot:
    def __init__(self):
        self.engine = None
        self.pending = 0
        self.switching = False
        self.change = threading.Lock()
        self.retry_at = 0


class Service:
    def __init__(self, state):
        self.state = state
        self.storage = Storage(state)
        self.cluster = Cluster()
        self.parser = Parser()
        self.profiles = load_profiles(self.parser)
        self.cv = threading.Condition()
        self.slots, self.starting = {}, set()
        self.stopping = threading.Event()
        limit = int(os.environ.get("PSPARQL_QUERY_CAPACITY", "32"))
        if limit < 1:
            raise ValueError("PSPARQL_QUERY_CAPACITY must be positive")
        self.capacity = threading.BoundedSemaphore(limit)
        self.build_slot = threading.Semaphore(1)
        self.max_databases = int(os.environ.get("PSPARQL_MAX_DATABASES", "2"))
        if self.max_databases < 1:
            raise ValueError("PSPARQL_MAX_DATABASES must be positive")
        self.catalog = sqlite3.connect(str(state / "catalog.sqlite"), check_same_thread=False)
        self.catalog.row_factory = sqlite3.Row
        self.catalog.executescript("""
            PRAGMA journal_mode=WAL;
            CREATE TABLE IF NOT EXISTS databases(name TEXT PRIMARY KEY, active TEXT, last_load TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS versions(db TEXT,version TEXT,manifest_sha TEXT NOT NULL,PRIMARY KEY(db,version));
            CREATE TABLE IF NOT EXISTS candidates(db TEXT,version TEXT PRIMARY KEY);
            CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY, kind TEXT NOT NULL, db TEXT NOT NULL,
                version TEXT NOT NULL, status TEXT NOT NULL, idem TEXT, fingerprint TEXT NOT NULL,
                details TEXT NOT NULL DEFAULT '{}', UNIQUE(kind,db,idem));
        """)
        self.workspace = Workbench(state, self.catalog, self.cv, self.storage)
        self.results_dir = state / "results"
        self.results_dir.mkdir(exist_ok=True)
        with self.catalog:
            self.catalog.execute("UPDATE jobs SET status='failed',details=? WHERE status NOT IN ('ready','succeeded','failed')",
                (json.dumps({"error":{"code":"ENGINE_RESTARTED","message":"Service restarted during this job"}}),))
        # Commit the terminal state before cleanup, including after a crash
        # between publishing the array and committing the successful result.
        for (job_id,) in self.catalog.execute("SELECT id FROM jobs WHERE kind='query' AND status='failed'"):
            ResultArray(self.results_dir, job_id).discard()
        published = self.resident_count()
        if published > self.max_databases:
            self.parser.close()
            self.catalog.close()
            raise ValueError(f"This state directory contains {published} active databases. "
                             f"Set PSPARQL_MAX_DATABASES to at least {published} or use a new PSPARQL_HTTP_STATE.")
        for row in self.catalog.execute("SELECT name FROM databases"):
            self.slots[row[0]] = Slot()
        threading.Thread(target=self.watch, daemon=True).start()

    def dbrow(self, name):
        return self.catalog.execute("SELECT * FROM databases WHERE name=?", (name,)).fetchone()

    def resident_count(self):
        return self.catalog.execute("""SELECT count(*) FROM databases d JOIN jobs j ON j.id=d.last_load
            WHERE (d.active IS NOT NULL AND NOT EXISTS(SELECT 1 FROM paused_graphs p WHERE p.db=d.name))
               OR j.status NOT IN ('ready','failed')""").fetchone()[0]

    def admit_database(self):
        if self.resident_count() >= self.max_databases:
            raise APIError(429, "DATABASE_CAPACITY", "All resident slots are in use. Pause an idle database and try again.")

    def job(self, kind, job_id):
        row = self.catalog.execute("SELECT * FROM jobs WHERE kind=? AND id=?", (kind, job_id)).fetchone()
        if row is None:
            raise APIError(404, "NOT_FOUND", "Job not found")
        result = {kind + "_id": row["id"], "database": row["db"], "version": row["version"], "status": row["status"]}
        result.update(json.loads(row["details"]))
        return result

    def replay(self, kind, name, key, signature, legacy=None):
        if key is None:
            return None
        if not key.strip() or len(key) > 256:
            raise APIError(400, "BAD_REQUEST", "Invalid Idempotency-Key")
        row = self.catalog.execute("SELECT id,fingerprint FROM jobs WHERE kind=? AND db=? AND idem=?",
                                   (kind, name, key)).fetchone()
        if row and row["fingerprint"] not in (signature, legacy):
            raise APIError(409, "IDEMPOTENCY_CONFLICT", "Key already used with different request parameters")
        return row[0] if row else None

    def update(self, job_id, status, details=None, history_label=None):
        with self.cv, self.catalog:
            self.catalog.execute("UPDATE jobs SET status=?,details=? WHERE id=?",
                                 (status, json.dumps(details or {}), job_id))
            if history_label is not None:
                self.workspace.append_history(job_id, history_label)
            self.cv.notify_all()

    def database(self, name):
        row = self.dbrow(name)
        if not row:
            raise APIError(404, "NOT_FOUND", "Database not found")
        slot = self.slots[name]
        if slot.switching:
            status = "switching" if row["active"] else "loading"
        elif row["active"]:
            status = "paused" if self.workspace.paused(name) else "ready" if slot.engine and slot.engine.alive() else "recovering"
        else:
            phase = self.job("load", row["last_load"])["status"]
            status = ("removed" if self.workspace.removed(name) else "failed") if phase in ("failed", "ready") else "loading"
        result = {"database": name, "active_version": row["active"], "status": status, "last_load_id": row["last_load"]}
        if status == "ready" and slot.engine.execution:
            result["execution"] = slot.engine.execution
        return result

    def resources(self):
        sizes = self.workspace.sizes()
        items = []
        for name, slot in self.slots.items():
            db = self.database(name)
            job = self.job("load", db["last_load_id"])
            active_job = job["status"] not in ("ready", "failed")
            pinned = name in self.workspace.pinned
            db.update(last_used=self.workspace.activity(name), size_bytes=sizes.get(name), pinned=pinned,
                      removable=bool(db["active_version"] and not (pinned or slot.pending or slot.switching or active_job)),
                      can_pause=db["status"] == "ready" and not (slot.pending or active_job))
            db["load"] = {key: job[key] for key in ("load_id", "version", "status", "error") if key in job}
            items.append(db)
        items.sort(key=lambda item: (item["last_used"] or 0, item["database"]))
        return {"cluster": self.cluster.settings(), "storage": self.workspace.usage(),
                "upload_limit_bytes": self.workspace.upload_limit, "databases": items,
                "resident": {"used": self.resident_count(), "limit": self.max_databases}}

    def load(self, body, key):
        fields(body, ("database", "source"), ("execution",))
        name = identifier(body["database"])
        signature = fingerprint(body)
        source = body["source"]
        uploaded = isinstance(source, dict) and "upload_id" in source
        if not uploaded:
            self.storage.source(source)
        with self.cv:
            prior = self.replay("load", name, key, signature)
            if prior:
                result = self.job("load", prior)
                return (200 if result["status"] in ("ready", "failed") else 202), result
            layout = self.cluster.selection(body["execution"]) if "execution" in body else None
            row = self.dbrow(name)
            if row and self.job("load", row["last_load"])["status"] not in ("ready", "failed"):
                raise APIError(409, "LOAD_IN_PROGRESS", "A version is already loading")
            if row and self.slots[name].switching:
                raise APIError(409, "DB_BUSY", "Wait for this graph operation to finish.")
            if not row or not row["active"] or self.workspace.paused(name):
                self.admit_database()
            job_id, version = "ld_" + uuid4().hex, "v_" + uuid4().hex
            upload = self.workspace.claim_upload(source) if uploaded else None
            try:
                self.enqueue_load(name, version, job_id, signature, key, layout, source, upload)
            except Exception:
                if upload is not None:
                    self.workspace.release_upload(upload, keep=True)
                raise
            return 202, self.job("load", job_id)

    def enqueue_load(self, name, version, job_id, signature, key, layout, source=None, upload=None):
        with self.catalog:
            self.catalog.execute("INSERT INTO jobs(id,kind,db,version,status,idem,fingerprint) VALUES(?,?,?,?,?,?,?)",
                                 (job_id, "load", name, version, "queued", key, signature))
            self.catalog.execute("INSERT OR IGNORE INTO databases VALUES(?,NULL,?)", (name, job_id))
            self.catalog.execute("UPDATE databases SET last_load=? WHERE name=?", (job_id, name))
            if source is not None:
                self.catalog.execute("INSERT INTO candidates VALUES(?,?)", (name, version))
        self.slots.setdefault(name, Slot())
        threading.Thread(target=self.build, args=(name, version, job_id, source, layout, upload), daemon=True).start()

    def configure(self, body, key):
        fields(body, ("database", "version"), ("execution",))
        name, version = identifier(body["database"]), identifier(body["version"])
        signature = "configure:" + fingerprint(body)
        with self.cv:
            prior = self.replay("load", name, key, signature)
            if prior:
                result = self.job("load", prior)
                return (200 if result["status"] in ("ready", "failed") else 202), result
            db = self.database(name)
            if db["active_version"] != version:
                raise APIError(409, "VERSION_MISMATCH", "The database version changed. Refresh and retry.")
            if db["status"] not in ("ready", "paused") or self.job("load", db["last_load_id"])["status"] not in ("ready", "failed"):
                raise APIError(409, "DB_BUSY", "Wait for this database's current operation to finish.")
            if db["status"] == "paused":
                self.admit_database()
            layout = self.cluster.selection(body["execution"]) if "execution" in body else self.workspace.placement(name, version)
            job_id = "ld_" + uuid4().hex
            self.enqueue_load(name, version, job_id, signature, key, layout)
            return 202, self.job("load", job_id)

    def detach_graph(self, body, remove):
        fields(body, ("database", "version", "last_used") if remove else ("database", "version"))
        name, version = identifier(body["database"]), identifier(body["version"])
        with self.cv:
            db = self.database(name)
            slot = self.slots[name]
            if remove and name in self.workspace.pinned:
                raise APIError(409, "PINNED_GRAPH", "This graph is protected by the server configuration.")
            if db["active_version"] != version or (remove and self.workspace.activity(name) != body["last_used"]):
                raise APIError(409, "GRAPH_CHANGED", "This graph changed or was queried. Review the latest storage list.")
            if (slot.switching or slot.pending or self.job("load", db["last_load_id"])["status"] not in ("ready", "failed")
                    or not slot.change.acquire(False)):
                raise APIError(409, "DB_BUSY", "This graph is being loaded or queried.")
            slot.switching = True
        try:
            if slot.engine:
                slot.engine.close()
            with self.cv, self.catalog:
                if remove:
                    self.workspace.retire(name)
                    self.catalog.execute("UPDATE databases SET active=NULL WHERE name=?", (name,))
                else:
                    self.workspace.pause(name)
                slot.engine = None
            return {"database": name, "status": "removing" if remove else "paused"}
        finally:
            with self.cv:
                slot.switching = False
                slot.change.release()
                self.cv.notify_all()

    def attach(self, name, version, layout):
        folder, base = self.storage.location(name, version)
        engine = Engine(base + "/graph", folder / "mpi.log", self.cluster.restore(layout))
        with self.cv:
            if self.stopping.is_set():
                raise APIError(503, "ENGINE_UNAVAILABLE", "Service stopping")
            self.starting.add(engine)
        try:
            engine.start()
            with self.cv:
                if self.stopping.is_set():
                    raise APIError(503, "ENGINE_UNAVAILABLE", "Service stopping")
                return engine
        except Exception:
            engine.close(force=True)
            with self.cv:
                self.starting.discard(engine)
            raise

    def activate(self, name, version, job_id, layout, size=None, checksum=None):
        slot = self.slots[name]
        candidate = None
        try:
            with slot.change:
                with self.cv:
                    slot.switching = True
                    self.update(job_id, "loading")
                    self.cv.wait_for(lambda: slot.pending == 0 or self.stopping.is_set())
                    if self.stopping.is_set():
                        raise APIError(503, "ENGINE_RESTARTED", "Service stopping")
                    old, slot.engine = slot.engine, None
                if old:
                    old.close()
                candidate = self.attach(name, version, layout)
                with self.cv:
                    if self.stopping.is_set():
                        raise APIError(503, "ENGINE_RESTARTED", "Service stopping")
                    with self.catalog:
                        if size is not None:
                            self.catalog.execute("INSERT INTO versions VALUES(?,?,?)", (name, version, checksum))
                            self.workspace.remember_size(name, version, size)
                            self.catalog.execute("DELETE FROM candidates WHERE version=?", (version,))
                            self.catalog.execute("UPDATE databases SET active=? WHERE name=?", (version, name))
                        self.workspace.save_placement(name, version, layout)
                        self.workspace.activate(name)
                        details = {"manifest_uri": self.storage.manifest_uri(name, version)}
                        if candidate.execution:
                            details["execution"] = candidate.execution
                        self.catalog.execute("UPDATE jobs SET status='ready', details=? WHERE id=?",
                                             (json.dumps(details), job_id))
                    slot.engine = candidate
                    self.starting.discard(candidate)
                    slot.switching = False
                    self.cv.notify_all()
        except Exception as exc:
            if candidate:
                candidate.close(force=True)
            with self.cv:
                self.starting.discard(candidate)
                slot.switching = False
            raise

    def build(self, name, version, job_id, source, layout, upload):
        try:
            if source is None:
                self.activate(name, version, job_id, layout)
            else:
                with self.build_slot:
                    if self.stopping.is_set():
                        raise APIError(503, "ENGINE_RESTARTED", "Service stopping")
                    folder, size = self.storage.build(name, version, source, lambda status: self.update(job_id, status),
                                                      self.workspace.admit_snapshot, upload)
                    self.activate(name, version, job_id, layout, size, digest(folder / "manifest.json"))
        except Exception as exc:
            logging.exception("Load %s failed", job_id)
            error = exc if isinstance(exc, APIError) else APIError(500, "LOAD_FAILED", str(exc))
            self.update(job_id, "failed", {"error": error.payload()})
        finally:
            if upload is not None:
                self.workspace.release_upload(upload)

    def watch(self):
        cleanup_after = 0
        workspace_cleanup = 0
        while not self.stopping.is_set():
            if time.monotonic() >= workspace_cleanup:
                try:
                    self.workspace.expire_uploads()
                    self.workspace.cleanup_retired()
                except OSError:
                    logging.exception("Workspace cleanup failed")
                workspace_cleanup = time.monotonic() + 5
            if time.monotonic() >= cleanup_after:
                with self.cv:
                    garbage = self.catalog.execute("""SELECT c.* FROM candidates c JOIN jobs j
                        ON j.db=c.db AND j.version=c.version AND j.kind='load' AND j.status='failed'
                        WHERE NOT EXISTS(SELECT 1 FROM versions v WHERE v.db=c.db AND v.version=c.version)""").fetchall()
                for row in garbage:
                    try:
                        self.storage.discard_candidate(row["db"], row["version"])
                        with self.cv, self.catalog:
                            self.catalog.execute("DELETE FROM candidates WHERE version=?", (row["version"],))
                    except Exception:
                        logging.exception("Failed to clean abandoned candidate %s", row["version"])
                        cleanup_after = time.monotonic() + 30
            with self.cv:
                targets = [(name, slot) for name, slot in self.slots.items()
                           if not slot.switching and not slot.pending and time.monotonic() >= slot.retry_at and
                           self.dbrow(name)["active"] and not self.workspace.paused(name)
                           and (not slot.engine or not slot.engine.alive())]
            for name, slot in targets:
                if not slot.change.acquire(False):
                    continue
                try:
                    with self.cv:
                        if slot.engine and slot.engine.alive():
                            continue
                        version = self.dbrow(name)["active"]
                        if not version or self.workspace.paused(name):
                            continue
                        old, slot.engine = slot.engine, None
                        layout = self.workspace.placement(name, version)
                        checksum = self.catalog.execute("SELECT manifest_sha FROM versions WHERE db=? AND version=?",
                                                        (name,version)).fetchone()[0]
                    if old:
                        old.close(force=True)
                    size = self.storage.verify_version(name, version, checksum)
                    engine = self.attach(name, version, layout)
                    with self.cv, self.catalog:
                        self.workspace.remember_size(name, version, size)
                        slot.engine = engine
                        self.starting.discard(engine)
                except Exception:
                    logging.exception("Recovering database %s failed", name)
                    slot.retry_at = time.monotonic() + 5
                finally:
                    slot.change.release()
            self.stopping.wait(1)

    def wait_result(self, job_id):
        # Called with cv held. A duplicate client waits for the same native execution.
        while True:
            result = self.job("query", job_id)
            if result["status"] in ("succeeded", "failed"):
                return result
            if self.stopping.is_set():
                raise APIError(503, "ENGINE_UNAVAILABLE", "Service stopping")
            self.cv.wait()

    def run_select(self, name, version, job_id, engine, parsed, mode, term_format):
        columns = parsed["columns"]
        names = ["?" + name for name in columns]
        triples, roles = self.storage.encode_query(name, version, parsed["patterns"], columns.values())
        encoded = time.monotonic()
        key = self.profiles.get(pattern_signature(parsed["patterns"]), "-")
        aggregate = parsed["count_star"]
        selection = (roles, parsed["distinct"], parsed["offset"], parsed["limit"])
        modified = parsed["distinct"] or parsed["offset"] or parsed["limit"] is not None
        if triples is None:
            native_count, plan = "0", {"source": "dictionary", "mode": "empty"}
        else:
            # Use the same native count as a count-only client on this snapshot.
            # DISTINCT and slices require counting the projected result.
            native_count, plan = engine.execute(triples, key, selection if modified else None)
        if mode == "count":
            return {"result_mode": mode, "match_count": native_count, "plan": plan}, encoded

        expected_rows = "1" if aggregate else native_count
        with ResultArray(self.results_dir, job_id) as output:
            if aggregate:
                output.append({names[0]: count_value(native_count, term_format)})
            elif native_count != "0":
                dictionary = self.storage.location(name, version)[0] / "terms.sqlite"
                with closing(RowDecoder(dictionary, self.storage.converter, term_format)) as decoder:
                    def write_rows(rows):
                        for row in decoder.decode(names, rows):
                            output.append(row)
                    reported, plan = engine.execute(triples, key, selection, write_rows)
                if reported != expected_rows:
                    raise APIError(500, "RESULT_INCOMPLETE",
                                   f"Expected {expected_rows} rows but binding enumeration reported {reported}")
            if output.count != int(expected_rows):
                raise APIError(500, "RESULT_INCOMPLETE",
                               f"Expected {expected_rows} rows but wrote {output.count} result records")
        return {"result_mode": mode, "variables": names, "term_format": term_format,
                "match_count": expected_rows, "plan": plan, "_result_bytes": output.size,
                "_result_sha256": output.checksum.hexdigest()}, encoded

    def query(self, body, key):
        fields(body, ("database", "sparql"), ("version", "result_mode", "term_format", "label"))
        name = identifier(body["database"])
        if "version" in body:
            identifier(body["version"])
        text = body["sparql"]
        mode = body.get("result_mode", "bindings")
        term_format = body.get("term_format", "value")
        label = body.get("label", "SPARQL query")
        if not isinstance(label, str) or not label.strip() or len(label) > 160 or any(ord(c) < 32 for c in label):
            raise APIError(400, "BAD_REQUEST", "A query label must be 1 to 160 characters.")
        if not isinstance(text, str) or not text.strip() or mode not in ("bindings", "count"):
            raise APIError(400, "BAD_REQUEST", "Expected SPARQL text and bindings or count mode")
        if term_format not in ("value", "ntriples") or (mode == "count" and "term_format" in body):
            raise APIError(400, "BAD_REQUEST", "term_format accepts value or ntriples in bindings mode")
        intent = dict(body, result_mode=mode)
        if mode == "bindings":
            intent["term_format"] = term_format
        signature = "select-v2:" + fingerprint(intent)
        # Keys issued by the count-only release still replay their original
        # operation. New keys distinguish omitted (bindings) from explicit count.
        legacy = (fingerprint(dict(body, result_mode="count"))
                  if "term_format" not in body and ("result_mode" not in body or mode == "count") else None)
        admitted_slot = False
        try:
            with self.cv:
                prior = self.replay("query", name, key, signature, legacy)
                if prior:
                    return self.wait_result(prior)
            parsed = self.parser.parse(text)
            with self.cv:
                prior = self.replay("query", name, key, signature, legacy)
                if prior:
                    return self.wait_result(prior)
                db = self.database(name)
                if db["status"] in ("switching", "recovering") or self.stopping.is_set():
                    raise APIError(503, "ENGINE_UNAVAILABLE", "Database is switching or recovering")
                if db["status"] != "ready":
                    raise APIError(409, "DB_NOT_READY", "Database is not ready")
                version = db["active_version"]
                if body.get("version", version) != version:
                    raise APIError(409, "VERSION_MISMATCH", "Requested version is not active")
                if not self.capacity.acquire(False):
                    raise APIError(429, "QUEUE_FULL", "Query queue is full")
                admitted_slot = True
                slot = self.slots[name]
                job_id = "q_" + uuid4().hex
                with self.catalog:
                    self.catalog.execute("INSERT INTO jobs(id,kind,db,version,status,idem,fingerprint) VALUES(?,?,?,?,?,?,?)",
                                         (job_id,"query",name,version,"queued",key,signature))
                    self.workspace.touch(name)
                slot.pending += 1
                engine = slot.engine
            try:
                start = time.monotonic()
                with engine.serial:
                    self.update(job_id, "running")
                    admitted = time.monotonic()
                    details, encoded = self.run_select(name, version, job_id, engine, parsed, mode, term_format)
                    end = time.monotonic()
                    details["timing_ms"] = {"queue": round(1000*(admitted-start),3), "encode": round(1000*(encoded-admitted),3),
                                            "execute": round(1000*(end-encoded),3)}
                    if engine.execution:
                        details["execution"] = engine.execution
                    self.update(job_id, "succeeded", details, history_label=label)
            except Exception as exc:
                logging.exception("Query %s failed", job_id)
                ResultArray(self.results_dir, job_id).discard()
                error = exc if isinstance(exc, APIError) else APIError(500, "QUERY_FAILED", str(exc))
                self.update(job_id, "failed", {"error": error.payload()}, history_label=label)
            finally:
                with self.cv:
                    slot.pending -= 1
                    self.cv.notify_all()
            with self.cv:
                return self.job("query", job_id)
        finally:
            if admitted_slot:
                self.capacity.release()

    def close(self):
        self.stopping.set()
        with self.cv:
            self.cv.notify_all()
            engines = {s.engine:bool(s.pending) for s in self.slots.values() if s.engine}
            engines.update((e, True) for e in self.starting)
        for engine, busy in engines.items():
            engine.close(force=busy)
        self.parser.close()


class Handler(BaseHTTPRequestHandler):
    timeout = 30  # Socket reads/writes only. Query execution has no HTTP wait deadline.

    def reply(self, status, data, location=None):
        size = data.pop("_result_bytes", None)
        if size is None:
            payload = json.dumps(data, ensure_ascii=True, allow_nan=False).encode()
            self.headers_for(status, len(payload), location)
            self.wfile.write(payload)
            return
        path = self.server.service.results_dir / (data["query_id"] + ".json")
        with open_result(path, data, size) as (rows, size):
            payload = json.dumps(data, ensure_ascii=True, allow_nan=False).encode()
            prefix = payload[:-1] + b',"results":'
            self.headers_for(status, len(prefix) + size + 1, location)
            try:
                self.wfile.write(prefix)
                shutil.copyfileobj(rows, self.wfile, length=128*1024)
                self.wfile.write(b"}")
            except OSError:
                # Headers have been sent. Content-Length lets clients detect a
                # short transfer; the completed job remains available for GET.
                self.close_connection = True

    def headers_for(self, status, length, location):
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(length))
        if location:
            self.send_header("Location", location)
        self.end_headers()

    def dispatch(self):
        path = urlsplit(self.path)
        service = self.server.service
        if self.command == "GET" and path.path in ("/resources/", "/history/") and not path.query:
            with service.cv:
                data = service.resources() if path.path == "/resources/" else service.workspace.history()
            return self.reply(200, data)
        if self.command == "POST" and path.path == "/uploads/" and not path.query:
            if self.headers.get_content_type() != "application/octet-stream" or self.headers.get("Transfer-Encoding"):
                raise APIError(415, "INVALID_UPLOAD", "Send a single NT file as application/octet-stream.")
            try:
                length = int(self.headers.get("Content-Length", ""))
            except ValueError as exc:
                raise APIError(411, "LENGTH_REQUIRED", "Provide the file length.") from exc
            return self.reply(201, service.workspace.upload(self.rfile, length))
        if path.path not in ("/load_db/", "/query/", "/configure/", "/pause/", "/remove_graph/"):
            raise APIError(404, "NOT_FOUND", "Unknown route")
        if self.command == "GET":
            if path.path in ("/configure/", "/pause/", "/remove_graph/"):
                raise APIError(405, "METHOD_NOT_ALLOWED", "Use POST for this operation.")
            params = parse_qs(path.query, keep_blank_values=True)
            if len(params) != 1 or any(len(v) != 1 for v in params.values()):
                raise APIError(400, "BAD_REQUEST", "Supply one job or database selector")
            name, values = next(iter(params.items()))
            value = identifier(values[0])
            with service.cv:
                if path.path == "/load_db/" and name == "database":
                    data = service.database(value)
                else:
                    kind = "load" if path.path == "/load_db/" else "query"
                    if name != kind + "_id":
                        raise APIError(400, "BAD_REQUEST", "Invalid selector")
                    data = service.job(kind, value)
            return self.reply(200, data)
        if path.query or self.headers.get_content_type() != "application/json":
            raise APIError(400, "BAD_REQUEST", "Expected an application/json POST")
        try:
            length = int(self.headers.get("Content-Length", ""))
            if not 0 < length <= 1024*1024:
                raise ValueError()
            body = json.loads(self.rfile.read(length).decode("utf-8"))
        except (ValueError, RecursionError):
            raise APIError(400, "BAD_REQUEST", "Expected a JSON body of at most 1 MiB")
        key = self.headers.get("Idempotency-Key")
        if path.path == "/load_db/":
            status, result = service.load(body, key)
            return self.reply(status, result, "/load_db/?load_id=" + result["load_id"])
        if path.path == "/configure/":
            status, result = service.configure(body, key)
            return self.reply(status, result, "/load_db/?load_id=" + result["load_id"])
        if path.path == "/remove_graph/":
            return self.reply(202, service.detach_graph(body, remove=True))
        if path.path == "/pause/":
            return self.reply(200, service.detach_graph(body, remove=False))
        result = service.query(body, key)
        status = 200
        if result["status"] == "failed":
            status = {"UNSUPPORTED_QUERY":422, "INVALID_RDF_TERM":422, "ENGINE_UNAVAILABLE":503,
                      "ENGINE_RESTARTED":503}.get(result["error"]["code"], 500)
        return self.reply(status, result)

    def do_GET(self):
        try:
            self.dispatch()
        except APIError as error:
            self.reply(error.status, {"error": error.payload()})
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception:
            logging.exception("HTTP request failed")
            self.reply(500, {"error": {"code":"INTERNAL_ERROR", "message":"See service log"}})

    do_POST = do_GET


if __name__ == "__main__":
    state = Path(sys.argv[1] if len(sys.argv) == 2 else os.environ["PSPARQL_HTTP_STATE"]).resolve()
    state.mkdir(mode=0o700, parents=True, exist_ok=True)
    daemon_lock = (state / "daemon.lock").open("a")
    fcntl.flock(daemon_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    address = (os.environ.get("PSPARQL_HTTP_HOST","0.0.0.0"), int(os.environ.get("PSPARQL_HTTP_PORT","8080")))
    with ThreadingHTTPServer(address, Handler) as http:
        http.service = Service(state)
        signal.signal(signal.SIGTERM, lambda *_: threading.Thread(target=http.shutdown, daemon=True).start())
        (state / "ready").write_text(str(os.getpid()))
        try:
            http.serve_forever()
        finally:
            http.service.close()
