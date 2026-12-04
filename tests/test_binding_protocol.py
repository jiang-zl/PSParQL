import io
from pathlib import Path
import sqlite3
import sys
import tempfile
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "HTTP-API"))
from engine import Engine
from results import RowDecoder
from storage import APIError


class BindingProtocolTest(unittest.TestCase):
    def engine(self, reply):
        engine = Engine("/graph", Path("mpi.log"))
        engine.alive = lambda: True
        engine.sock = Mock()
        engine.reader = io.BytesIO(reply)
        engine.close = Mock()
        return engine

    def test_decoder_failure_drains_all_rows_before_next_query(self):
        engine = self.engine(b"ROWS 2050 general root -\n" + b"3\n"*2050 + b"END\nRESULT 7 general star -\n")
        selection = ([-1], False, 0, None)
        consume = Mock(side_effect=OSError("spool full"))
        with self.assertRaisesRegex(OSError, "spool full"):
            engine.execute([(-1, 1, -2)], "-", selection, consume)
        consume.assert_called_once()
        self.assertEqual(engine.execute([(-1, 1, -2)], "-")[0], "7")
        engine.close.assert_not_called()

    def test_incomplete_frame_cannot_be_published_as_a_success(self):
        for reply in (b"ROWS 2 general root -\n1\n", b"ROWS 1 general root -\n1\nERROR ROW_STORAGE_FAILED\n"):
            engine = self.engine(reply)
            with self.assertRaises(APIError) as exc:
                engine.execute([(-1, 1, -2)], "-", ([-1], False, 0, None), lambda rows: None)
            self.assertEqual(exc.exception.code, "ENGINE_UNAVAILABLE")
            engine.close.assert_called_once_with(force=True)

    def test_zero_is_a_real_dictionary_id(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "terms.sqlite"
            db = sqlite3.connect(path)
            try:
                db.execute("CREATE TABLE terms(ns,id,term)")
                db.executemany("INSERT INTO terms VALUES(?,?,?)", [(0,0,"<urn:zero>"),(1,0,"<urn:predicate>")])
                db.commit()
            finally:
                db.close()
            decoder = RowDecoder(path, "", "ntriples")
            try:
                self.assertEqual(list(decoder.decode(["x","missing"], [(0,-1)])), [{"x":"<urn:zero>", "missing":None}])
            finally:
                decoder.close()

    def test_large_terms_respect_decode_and_cache_byte_budgets(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "terms.sqlite"
            terms = [f'"{i}{"x" * (8192 if i == 12 else 128)}"' for i in range(13)]
            db = sqlite3.connect(path)
            db.execute("CREATE TABLE terms(ns,id,term)")
            db.executemany("INSERT INTO terms VALUES(0,?,?)", enumerate(terms))
            db.commit()
            db.close()
            decoder = RowDecoder(path, "", "ntriples")
            decoder.cache_budget, decoder.block_budget = 1200, 350
            def formatted(tokens):
                self.assertTrue(len(tokens) == 1 or sum(len(t.encode()) for t in tokens) <= decoder.block_budget)
                return tokens
            decoder.values = formatted
            try:
                rows = [(i, (i + 1) % len(terms)) for i in range(len(terms))] * 3
                values = list(decoder.decode(["a", "b"], rows))
                self.assertEqual(values, [{"a":terms[a], "b":terms[b]} for a, b in rows])
                self.assertLessEqual(decoder.cache_bytes, decoder.cache_budget)
                self.assertNotIn(12, decoder.cache)
            finally:
                decoder.close()
