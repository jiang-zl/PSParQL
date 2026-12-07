import io
import json
from pathlib import Path
import sqlite3
import sys
import tempfile
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "HTTP-API"))
from engine import Engine
from results import RowDecoder, open_result
from server import Service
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
        for reply in (b"ROWS 2 general root -\n1\n", b"ROWS 1 general root -\n1\nERROR ROW_STORAGE_FAILED\n",
                      b"ROWS 1 general root -\n1\n2\nEND\n", b"ROWS 2 general root -\n1\nEND\n"):
            engine = self.engine(reply)
            with self.assertRaises(APIError) as exc:
                engine.execute([(-1, 1, -2)], "-", ([-1], False, 0, None), lambda rows: None)
            self.assertEqual(exc.exception.code, "ENGINE_UNAVAILABLE")
            engine.close.assert_called_once_with(force=True)

    def test_trusted_count_must_agree_with_frame_and_written_rows(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            with sqlite3.connect(directory/"terms.sqlite") as db:
                db.execute("CREATE TABLE terms(ns,id,term)")
                db.execute("INSERT INTO terms VALUES(0,0,'<urn:value>')")
            service = object.__new__(Service)
            service.results_dir, service.profiles, service.storage = directory, {}, Mock()
            service.storage.encode_query.return_value = ([(-1,0,-2)], [-2])
            service.storage.location.return_value = (directory,None)
            parsed = {"patterns":[["?a","<urn:p>","?b"]], "columns":{"b":"?b"}, "count_star":False,
                      "distinct":False, "offset":0, "limit":None}
            # The real socket reader separately checks that the frame contains its
            # advertised number of rows. Here each side can also fail independently.
            for i,(reported,delivered) in enumerate([(1,1),(3,3),(2,1),(2,3)]):
                with self.subTest(reported=reported, delivered=delivered):
                    def execute(triples, key, selection=None, consume=None):
                        if consume is None:
                            self.assertIsNone(selection)
                            return "2", {"source":"general","mode":"reuse"}
                        consume([(0,)] * delivered)
                        return str(reported), {"source":"general","mode":"root"}
                    engine = Mock()
                    engine.execute.side_effect = execute
                    job_id = f"q_{i}"
                    with self.assertRaises(APIError) as exc:
                        service.run_select("demo","v",job_id,engine,parsed,"bindings","ntriples")
                    self.assertEqual(exc.exception.code, "RESULT_INCOMPLETE")
                    self.assertFalse((directory/(job_id+".json")).exists())
                    self.assertEqual(engine.execute.call_count, 2)

    def test_legacy_results_replay_prefixes_and_count_values(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "old.json"
            # Cross a block boundary inside a quoted Unicode value, including
            # text resembling separators and field names.
            large = '雪},{",\"?' * 15000
            for names,original,old_count,fmt in [
                    (["a","b"],[{"a":large,"b":None}]*2,"2","value"),
                    ([],[{},{}],"2","value"), (["v"],[],"0","value"),
                    (["n"],[{"n":"0"}],"0","value"), (["n"],[{"n":"9"}],"9","value"),
                    (["n"],[{"n":'"2"^^<http://www.w3.org/2001/XMLSchema#integer>'}],"2","ntriples")]:
                path.write_text(json.dumps(original,ensure_ascii=False,separators=(",",":")),encoding="utf-8")
                job = {"variables":names,"match_count":old_count,"term_format":fmt}
                with open_result(path, job, path.stat().st_size) as (stream, size):
                    data = stream.read()
                    self.assertEqual(len(data),size)
                    self.assertEqual(json.loads(data),[{"?"+k:v for k,v in row.items()} for row in original])
                    self.assertEqual(job["variables"],["?"+v for v in names])
                    self.assertEqual(int(job["match_count"]),len(original))
            for data in ('[{"n":"wrong"}]', '[{"n":"1"},]', '[{"n":"1"}]x', '[{"bad":"1"}]'):
                path.write_text(data)
                job = {"variables":["n"],"match_count":"2","term_format":"value"}
                with self.assertRaises(APIError) as exc:
                    with open_result(path, job, path.stat().st_size):
                        self.fail("An incomplete legacy result was accepted")
                self.assertEqual(exc.exception.code,"RESULT_UNAVAILABLE")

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
                self.assertEqual(list(decoder.decode(["?x","?missing"], [(0,-1)])),
                                 [{"?x":"<urn:zero>", "?missing":None}])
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
                values = list(decoder.decode(["?a", "?b"], rows))
                self.assertEqual(values, [{"?a":terms[a], "?b":terms[b]} for a, b in rows])
                self.assertLessEqual(decoder.cache_bytes, decoder.cache_budget)
                self.assertNotIn(12, decoder.cache)
            finally:
                decoder.close()
