import io
import os
from pathlib import Path
import sqlite3
import sys
from tempfile import TemporaryDirectory
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "HTTP-API"))
from cluster import Cluster
from engine import Engine
from storage import APIError
from workbench import Workbench


class LayoutTests(unittest.TestCase):
    def test_pick_at_most_twelve_hosts_and_apply_rank_overrides(self):
        with TemporaryDirectory() as temp:
            hosts = Path(temp) / "hosts"
            hosts.write_text("master:8\n" + "\n".join(f"worker{i}" for i in range(1, 14)))
            with patch.dict(os.environ, PSPARQL_HOSTS=str(hosts), PSPARQL_RANKS="12", PSPARQL_THREADS="4",
                            PSPARQL_MAX_THREADS_PER_NODE="8"):
                cluster = Cluster()
            spec = {"nodes": 12, "threads_per_node": 3, "overrides": {"worker11": 7}}
            layout = cluster.selection(spec)
            self.assertEqual(layout[0], {"host": "master", "threads": 3})
            self.assertEqual(layout[-1], {"host": "worker11", "threads": 7})
            for change in ({"nodes": 13}, {"nodes": True}, {"nodes": 2}, {"threads_per_node": 9},
                           {"overrides": {"outside": 1}}, {"overrides": {"worker2": False}}):
                with self.assertRaises(APIError):
                    cluster.selection(dict(spec, **change))
            self.assertEqual(cluster.restore(layout), layout)

    def test_engine_checks_real_ranks_and_threads(self):
        layout = [{"host": "master", "threads": 4}, {"host": "worker1", "threads": 2}]
        proc = Engine("/graph", Path("/log"), layout)
        proc.confirm_execution(b"READY master=4 worker1=2\n", 2)
        self.assertEqual(proc.execution, {"nodes": 2, "ranks": 2, "placement": layout})
        for bad in (b"READY\n", b"READY master=4 master=2\n", b"READY master=4 worker1=4\n", b"READY master=4\n"):
            with self.assertRaises(OSError):
                proc.confirm_execution(bad, 2)
        Engine("/graph", Path("/log")).confirm_execution(b"READY\n", 2)


class WorkspaceTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.db = sqlite3.connect(self.root / "catalog.sqlite")
        self.addCleanup(self.db.close)
        self.db.row_factory = sqlite3.Row
        self.db.executescript("""
            CREATE TABLE jobs(id TEXT PRIMARY KEY, db TEXT, version TEXT, status TEXT, details TEXT);
            CREATE TABLE versions(db TEXT, version TEXT, PRIMARY KEY(db,version));
        """)
        self.storage = Mock(base=self.root, reserve_bytes=0)
        with patch.dict(os.environ, PSPARQL_UPLOAD_LIMIT_BYTES="16", PSPARQL_GRAPH_QUOTA_BYTES="100"):
            self.ws = Workbench(self.root, self.db, threading.Condition(), self.storage)

    def test_stage_claim_and_abort_upload(self):
        self.assertEqual(self.ws.upload(io.BytesIO(b"abcdef"), 3)["bytes"], 3)
        path = next(self.ws.uploads.glob("*.nt"))
        self.assertEqual(path.read_bytes(), b"abc")
        source = {"format": "ntriples", "upload_id": path.stem}
        self.assertEqual(self.ws.claim_upload(source), path)
        with self.assertRaises(APIError) as duplicate:
            self.ws.claim_upload(source)
        self.assertEqual(duplicate.exception.code, "UPLOAD_IN_USE")
        with self.assertRaises(APIError) as incomplete:
            self.ws.upload(io.BytesIO(b"short"), 8)
        self.assertEqual(incomplete.exception.code, "INCOMPLETE_UPLOAD")
        self.assertFalse(list(self.ws.uploads.glob("*.part")))
        self.assertEqual(self.ws.reservations, 0)
        self.ws.release_upload(path)
        self.assertFalse(path.exists())

    def test_old_snapshot_measurement_and_quota(self):
        self.db.execute("INSERT INTO versions VALUES('existing','v_example')")
        self.storage.snapshot_size.return_value = 75
        self.ws.admit_snapshot(25)
        self.assertEqual(self.ws.usage()["used_bytes"], 75)
        self.assertEqual(self.ws.usage()["unmeasured_snapshots"], 0)
        with self.assertRaisesRegex(APIError, "quota"):
            self.ws.admit_snapshot(26)

    def test_history_is_shared_newest_first_and_keeps_the_original_jobs(self):
        with self.db:
            for i in range(24):
                self.db.execute("INSERT INTO jobs VALUES(?,?,'v_example','succeeded','{}')", (f"q_{i}", f"db_{i % 2}"))
                self.ws.append_history(f"q_{i}", "SELECT query")
        history = self.ws.history()
        self.assertEqual(history["limit"], 20)
        self.assertEqual([row["query_id"] for row in history["queries"]], [f"q_{i}" for i in range(23, 3, -1)])
        self.assertEqual({row["database"] for row in history["queries"]}, {"db_0", "db_1"})
        self.assertEqual(self.db.execute("SELECT count(*) FROM jobs").fetchone()[0], 24)


if __name__ == "__main__":
    unittest.main()
