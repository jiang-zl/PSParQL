"""Black-box curl + MPI acceptance test; uses the local-HDFS adapter and private state."""
from concurrent.futures import ThreadPoolExecutor
from collections import Counter
import json
import hashlib
import os
from pathlib import Path
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile
import time

REPO = Path(__file__).resolve().parents[1]
API = REPO / "HTTP-API"


def test(tmp):
    state, imports = tmp / "state", tmp / "imports"
    imports.mkdir()
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    env = dict(os.environ, PSPARQL_FS="local", PSPARQL_HTTP_HOST="0.0.0.0", PSPARQL_HTTP_PORT=str(port),
               PSPARQL_HTTP_STATE=str(state), PSPARQL_IMPORT_ROOT=str(imports), PSPARQL_RANKS="2", PSPARQL_THREADS="2",
               PSPARQL_QUERY_CAPACITY="8", PSPARQL_MAX_DATABASES="2")
    env.pop("PSPARQL_HOSTS", None)
    def service(action, check=True):
        return subprocess.run([str(API/"service.sh"), action], env=env, cwd=tmp, check=check, timeout=180)
    def request(path, body=None, key=None, expected=200, host="127.0.0.1"):
        cmd = ["curl", "--silent", "--show-error", "--noproxy", "*", "--max-time", "100", "-w", "\n%{http_code}"]
        if key:
            cmd.extend(["-H", "Idempotency-Key: " + key])
        if body is not None:
            cmd.extend(["-H", "Content-Type: application/json", "--data-binary", json.dumps(body)])
        raw = subprocess.check_output(cmd + [f"http://{host}:{port}" + path], text=True)
        record, code = raw.rsplit("\n", 1)
        assert int(code) == expected, (path, code, record)
        return json.loads(record)
    def wait(path, statuses, field="status"):
        end = time.monotonic() + 90
        while time.monotonic() < end:
            job = request(path)
            if job[field] in statuses:
                return job
            time.sleep(0.1)
        raise AssertionError((path, job))
    q4 = (REPO/"benchmarks/queries/yago2/variants/q4-reciprocal.rq").read_text()
    q3 = (REPO/"benchmarks/queries/yago2/3.rq").read_text()
    def query(text, count, result_mode=None, term_format=None, **kwargs):
        body = {"database":"demo", "sparql":text}
        if result_mode is not None:
            body["result_mode"] = result_mode
        if term_format is not None:
            body["term_format"] = term_format
        result = request("/query/", body, **kwargs)
        assert (result["status"],result["match_count"]) == ("succeeded",str(count)), (result["status"],result["match_count"], count)
        if result_mode == "count":
            assert "results" not in result
        else:
            assert isinstance(result["results"], list)
            assert len(result["results"]) == int(result["match_count"]) == count
            assert all(name.startswith("?") for name in result["variables"])
            assert all(list(row) == result["variables"] for row in result["results"])
        return result
    raw = imports/"raw"; raw.mkdir()
    shutil.copyfile(API/"demo.nt", raw/"a.nt")
    (raw/"b.nt").write_text((API/"demo.nt").read_text().splitlines()[0]+'\n_:x <urn:p> "x"@EN .\n')
    with (raw/"a.nt").open("a") as f:
        yago = "http://yago-knowledge.org/resource/"
        for predicate, value in (("hasAcademicAdvisor","<urn:bob>"),("hasGivenName",'"Alice"'),
                                 ("hasFamilyName",'"Jones"'),("hasFamilyName",'"Smith"')):
            f.write(f"<urn:alice> <{yago}{predicate}> {value} .\n")
        f.write('_:x <urn:p> "x"@en .\n<urn:item> <urn:id> "01"^^<http://www.w3.org/2001/XMLSchema#integer> .\n')
        f.write('<urn:course> <http://www.w3.org/1999/02/22-rdf-syntax-ns#type> <http://swat.cse.lehigh.edu/onto/univ-bench.owl#Course> .\n'
                '<urn:course> <http://swat.cse.lehigh.edu/onto/univ-bench.owl#name> "Course" .\n'
                '<urn:course> <urn:other> <http://swat.cse.lehigh.edu/onto/univ-bench.owl#Course> .\n')
        for i in range(16):
            f.write(f'<urn:hub> <urn:choice> <urn:v{i}> .\n')
        f.write('<urn:a> <urn:label> "Same"@en .\n<urn:a> <urn:label> "Same"@fr .\n'
                '<urn:b> <urn:label> "Same"@en .\n<urn:人> <urn:unicode> "雪\\nA\\t\\"B\\"\\\\C" .\n')
        f.write('<urn:l> <urn:r> <urn:r1> .\n<urn:r1> <urn:r> <urn:l> .\n<urn:l> <urn:r> <urn:l> .\n'
                '<urn:alone> <urn:r> <urn:l> .\n<urn:l> <urn:second> <urn:r1> .\n')
    payload = {"database":"demo","source":{"format":"ntriples","uri":raw.as_uri()}}
    try:
        service("start"); service("start"); service("status")
        host = subprocess.check_output(["hostname","-I"],text=True).split()[0]
        job = request("/load_db/",payload,"demo-import",202,host)
        check = wait("/load_db/?load_id="+job["load_id"], {"ready","failed"})
        assert check["status"]=="ready",check
        version=job["version"]; marker=state/"snapshots"/"demo"/version
        assert request("/load_db/",payload,"demo-import")["load_id"]==job["load_id"]
        assert request("/load_db/?database=demo")["active_version"]==version
        def rank_pid(directory):
            import re
            return int(re.findall(r"RESIDENT_GRAPH .*?pid=(\d+)", (directory/"mpi.log").read_text())[-1])
        # An entire session can answer even after its encoded graph disappears.
        graph=marker/"graph"; moved=marker/"test-away";graph.rename(moved)
        try:
            for number in (1, 2):
                sparql = (REPO/f"benchmarks/queries/yago2/{number}.rq").read_text()
                rows = query(sparql,2)["results"]
                assert sorted((r["?GivenName"],r["?FamilyName"]) for r in rows) == [("Alice","Jones"),("Alice","Smith")]
                query(sparql,2,result_mode="count")
            assert query(q4,2,result_mode="count",host=host)["plan"]["mode"]=="yago-reciprocal"
            couples = query(q4,2,host=host)
            assert couples["variables"] == ["?name1","?name2"]
            assert sorted((r["?name1"],r["?name2"]) for r in couples["results"]) == [("Alice","Bob"),("Bob","Alice")]
            people = query("SELECT ?person ?name WHERE { ?person <http://yago-knowledge.org/resource/hasPreferredName> ?name }",2)
            assert sorted((r["?person"],r["?name"]) for r in people["results"]) == [("urn:alice","Alice"),("urn:bob","Bob")]
            assert query("SELECT ?x WHERE {?x <urn:r> ?x}",1)["results"] == [{"?x":"urn:l"}]
            parallel = query("SELECT ?y ?x WHERE {?x <urn:r> ?y . ?x <urn:second> ?y}",1)
            assert parallel["results"] == [{"?y":"urn:r1","?x":"urn:l"}]
            coactors = query(q3,4)["results"]
            assert {(r["?name1"],r["?name2"]) for r in coactors} == {(a,b) for a in ("Alice","Bob") for b in ("Alice","Bob")}
            assert len(coactors) == 4
            label_q = "SELECT ?t WHERE { ?s <urn:label> ?t }"
            assert query(label_q,3)["results"] == [{"?t":"Same"}]*3
            distinct_q = label_q.replace("SELECT","SELECT DISTINCT")
            assert {r["?t"] for r in query(distinct_q,2,term_format="ntriples")["results"]} == {'"Same"@en','"Same"@fr'}
            assert query(distinct_q+" OFFSET 1 LIMIT 1",1)["results"] == [{"?t":"Same"}]
            query(distinct_q+" OFFSET 1 LIMIT 1",1,result_mode="count")
            name_pat = "?p <urn:unicode> ?name"
            assert query(f"SELECT (?name AS ?姓名) ?p ?absent WHERE {{ {name_pat} }}",1)["results"] == [
                {"?姓名":'雪\nA\t"B"\\C', "?p":"urn:人", "?absent":None}]
            assert query(f"SELECT * WHERE {{ {name_pat} }}",1)["variables"] == ["?p","?name"]
            assert query("SELECT * WHERE { _:hidden <urn:p> ?label }",2)["results"] == [{"?label":"x"}]*2
            ground_projection='SELECT * WHERE { _:hidden <urn:p> "x"@en }'
            assert query(ground_projection,2)["results"] == [{},{}]
            assert query(ground_projection.replace("SELECT", "SELECT DISTINCT"),1)["results"] == [{}]
            scoped = query('SELECT ?x WHERE { ?x <urn:p> "x"@en }',2)["results"]
            assert len({r["?x"] for r in scoped if r["?x"].startswith("_:")}) == 2
            assert query("SELECT * WHERE { <urn:hub> <urn:choice> <urn:v1> }",1)["results"] == [{}]
            assert query("SELECT ?x WHERE { ?x <urn:absent> ?v }",0)["results"] == []
            assert query("SELECT ?v WHERE { <urn:alice> <urn:choice> ?v }",0)["results"] == []
            assert query("SELECT (COUNT(*) AS ?total) WHERE { ?x <urn:absent> ?v }",1)["results"] == [{"?total":"0"}]
            assert query("SELECT ?id WHERE { <urn:item> <urn:id> ?id }",1)["results"] == [{"?id":"01"}]
            assert query("SELECT ?id WHERE { <urn:item> <urn:id> ?id }",1,term_format="ntriples")["results"] == [
                {"?id":'"01"^^<http://www.w3.org/2001/XMLSchema#integer>'}]
            assert query(q4+" LIMIT 0",0)["results"] == []
            assert query(q4+" OFFSET 5",0)["results"] == []
            ub='PREFIX ub: <http://swat.cse.lehigh.edu/onto/univ-bench.owl#> '
            assert query(ub+'SELECT * WHERE { ?s ub:name ?n . ?s a ub:Course }',1)["plan"]["profile"]=="LUBM_Q2"
            assert query(ub+'SELECT * WHERE { ?s ub:name ?n . ?s <urn:other> ub:Course }',1)["plan"]["source"]=="general"
            def fan(n):
                return "SELECT * WHERE {"+" ".join(f"<urn:hub> <urn:choice> ?v{i} ." for i in range(n))+"}"
            query(fan(14), 16**14,result_mode="count")
            assert request("/query/",{"database":"demo","sparql":fan(16),"result_mode":"count"},expected=500)["error"]["code"]=="COUNT_OVERFLOW"
            assert len(query(fan(16)+" LIMIT 2 OFFSET 1",2)["results"]) == 2
            limited_distinct = fan(16).replace("SELECT *", "SELECT DISTINCT ?v0")
            assert len({r["?v0"] for r in query(limited_distinct+" LIMIT 2",2)["results"]}) == 2
            assert len(query(limited_distinct+" OFFSET 1 LIMIT 1",1)["results"]) == 1
            query(fan(16).replace("SELECT *","SELECT DISTINCT *")+" LIMIT 50000",50000,result_mode="count")
            projected=query(fan(4).replace("SELECT *", "SELECT ?v0"),16**4)
            assert Counter(r["?v0"] for r in projected["results"]) == {f"urn:v{i}":16**3 for i in range(16)}
            assert request("/query/?query_id="+projected["query_id"]) == projected
            aggregate = 'SELECT (COUNT(*) AS ?n) WHERE { ?x <urn:p> "x"@en }'
            assert query(aggregate,1)["results"] == [{"?n":"2"}]
            assert query(aggregate,1,term_format="ntriples")["results"] == [
                {"?n":'"2"^^<http://www.w3.org/2001/XMLSchema#integer>'}]
            query(aggregate,2,result_mode="count")
            query('SELECT * WHERE { ?x <urn:id> "1"^^<http://www.w3.org/2001/XMLSchema#integer> }',0)
            assert query('SELECT * WHERE { ?x <urn:unknown> ?y }',0)["plan"]["mode"]=="empty"
            with ThreadPoolExecutor(6) as pool:
                records=list(pool.map(lambda i:query(q4 if i%2 else q3,2 if i%2 else 4,
                                       key="shared-query" if i%2 else None),range(6)))
            assert len({r["query_id"] for r in records[1::2]})==1
            assert len({r["query_id"] for r in records[::2]})==3
            # Holding rank 0 briefly makes the request exceed the old one-second boundary.
            rank = rank_pid(marker)
            os.kill(rank,signal.SIGSTOP)
            with ThreadPoolExecutor(1) as pool:
                try:
                    waiting = pool.submit(query,q4,2)
                    time.sleep(1.3)
                    assert not waiting.done()
                    assert request("/load_db/?database=demo")["status"]=="ready"
                finally:
                    os.kill(rank,signal.SIGCONT)
                assert waiting.result()["status"]=="succeeded"
            result = records[1]
            assert request("/query/?query_id="+result["query_id"])==result
            # Failure to create AND to remove a partial spool must still leave
            # a failed job that can be replayed instead of waiting indefinitely.
            spool = state / "results"
            saved = state / "results-away"
            spool.rename(saved)
            try:
                spool.write_bytes(b"not a directory")
                body = {"database":"demo","sparql":q4}
                failure = request("/query/", body, "bad-spool", 500)
                assert failure["status"] == "failed" and "results" not in failure
                assert request("/query/", body, "bad-spool", 500) == failure
                assert query(q4,2,result_mode="count")["match_count"] == "2"
            finally:
                spool.unlink()
                saved.rename(spool)
            assert (marker/"mpi.log").read_text().count("RESIDENT_GRAPH")==1
            for sparql,code in [("BAD",400),("ASK WHERE {?x <urn:p> ?o}",422),
                    ("SELECT * WHERE {?a ?p ?b}",422),("SELECT * WHERE {?a <urn:p> ?b OPTIONAL {?b <urn:q> ?c}}",422)]:
                assert "error" in request("/query/",{"database":"demo","sparql":sparql},expected=code)
            request("/query/",{"database":"demo","sparql":q4,"wait_ms":1},expected=400)
        finally:
            moved.rename(graph)
        bad=imports/"bad.nt";bad.write_text('<urn:s> <urn:p> "truncated before dot"\n')
        b=request("/load_db/",{"database":"demo","source":{"format":"ntriples","uri":bad.as_uri()}},expected=202)
        assert wait("/load_db/?load_id="+b["load_id"],{"failed","ready"})["status"]=="failed"
        assert query(q4,2)["version"]==version
        env["PSPARQL_QUERY_CAPACITY"]="1"
        # A persisted v1 key for a request that omitted result_mode must
        # continue to identify its original count-only job after upgrade.
        old_hash = hashlib.sha256(json.dumps({"database":"demo","sparql":q4,"result_mode":"count"},
                                             sort_keys=True,separators=(",",":")).encode()).hexdigest()
        with sqlite3.connect(str(state/"catalog.sqlite")) as db:
            db.execute("INSERT INTO jobs(id,kind,db,version,status,idem,fingerprint,details) VALUES(?,?,?,?,?,?,?,?)",
                       ("q_legacy","query","demo",version,"succeeded","legacy-count",old_hash,
                        json.dumps({"match_count":"2","plan":{"source":"family","mode":"yago-reciprocal","profile":"YAGO_Q4"}})))
            # A pre-upgrade bindings job must also replay under the current
            # response contract, with no need to run its graph query again.
            old_body = b'[{"name1":"Alice","name2":"Bob"},{"name1":"Bob","name2":"Alice"}]'
            (state/"results"/"q_old_rows.json").write_bytes(old_body)
            old_details = {"result_mode":"bindings","variables":["name1","name2"],"term_format":"value",
                           "match_count":"2","_result_bytes":len(old_body),"plan":couples["plan"]}
            db.execute("""INSERT INTO jobs SELECT 'q_old_rows',kind,db,version,status,'old-rows',fingerprint,?
                          FROM jobs WHERE idem='shared-query'""", (json.dumps(old_details),))
        service("restart")
        assert wait("/load_db/?database=demo",{"ready"})["active_version"]==version
        legacy = request("/query/",{"database":"demo","sparql":q4},"legacy-count")
        assert legacy["query_id"] == "q_legacy" and "results" not in legacy
        request("/query/",{"database":"demo","sparql":q4,"result_mode":"bindings"},"legacy-count",409)
        old_result = request("/query/?query_id=q_old_rows")
        assert old_result["variables"] == ["?name1","?name2"]
        assert old_result["results"] == [{"?name1":"Alice","?name2":"Bob"},{"?name1":"Bob","?name2":"Alice"}]
        assert old_result == query(q4,2,key="old-rows")
        # A different array can occupy exactly the original number of bytes.
        file = state/"results"/(result["query_id"]+".json")
        original = file.read_bytes()
        try:
            file.write_bytes(b"[{}]".ljust(len(original)))
            assert request("/query/?query_id="+result["query_id"],expected=500)["error"]["code"] == "RESULT_UNAVAILABLE"
            assert request("/query/",{"database":"demo","sparql":q4},"shared-query",500)["error"]["code"] == "RESULT_UNAVAILABLE"
        finally:
            file.write_bytes(original)
        assert query(q3,4)["version"]==version
        # Retries reuse existing jobs even when the only execution slot is occupied.
        rank=rank_pid(marker)
        os.kill(rank,signal.SIGSTOP)
        with ThreadPoolExecutor(2) as pool:
            try:
                first=pool.submit(query,q3,4,key="capacity-retry")
                end=time.monotonic()+10
                with sqlite3.connect(str(state/"catalog.sqlite")) as db:
                    while not db.execute("SELECT 1 FROM jobs WHERE idem='capacity-retry' AND status='running'").fetchone():
                        assert time.monotonic()<end
                        time.sleep(.05)
                duplicate=pool.submit(request,"/query/",{"database":"demo","sparql":q3,"result_mode":"bindings"},"capacity-retry")
                query(q4,2,key="shared-query")
                request("/query/",{"database":"demo","sparql":q3},expected=429)
            finally:
                os.kill(rank,signal.SIGCONT)
            assert first.result()["query_id"]==duplicate.result()["query_id"]
        b=request("/load_db/",{"database":"copy","source":{"format":"psparql_snapshot","uri":check["manifest_uri"]}},expected=202)
        assert wait("/load_db/?load_id="+b["load_id"],{"failed","ready"})["status"]=="ready"
        assert request("/query/",{"database":"copy","sparql":q4})["match_count"]=="2"
        broken = imports/"invalid";shutil.copytree(marker,broken)
        with sqlite3.connect(str(broken/"terms.sqlite")) as db:
            db.executescript("ALTER TABLE terms RENAME TO old; CREATE TABLE terms(ns,id); INSERT INTO terms SELECT ns,id FROM old; DROP TABLE old;")
        m=json.loads((broken/"manifest.json").read_text())
        m["dictionary"]["sha256"]=hashlib.sha256((broken/"terms.sqlite").read_bytes()).hexdigest()
        (broken/"manifest.json").write_text(json.dumps(m))
        failure=request("/load_db/",{"database":"demo","source":{"format":"psparql_snapshot","uri":(broken/"manifest.json").as_uri()}},expected=202)
        assert wait("/load_db/?load_id="+failure["load_id"],{"failed","ready"})["error"]["code"]=="SNAPSHOT_MISMATCH"
        assert query(q4,2)["version"]==version
        v2=imports/"small.nt";v2.write_text('<urn:user> <urn:p> "v2" .\n')
        b=request("/load_db/",{"database":"demo","source":{"format":"ntriples","uri":v2.as_uri()}},expected=202)
        assert wait("/load_db/?load_id="+b["load_id"],{"failed","ready"})["status"]=="ready"
        request("/query/",{"database":"demo","version":version,"sparql":q4},expected=409)
        assert query(q4,2,key="shared-query")["version"]==version
        assert query(q4,0)["version"]==b["version"]
        assert request("/query/?query_id="+couples["query_id"]) == couples
        # Kill the controller while rank 0 is stopped inside a synchronous request.
        current = state/"snapshots"/"demo"/b["version"]
        rank = rank_pid(current)
        os.kill(rank, signal.SIGSTOP)
        live_text='SELECT * WHERE {?a <urn:p> ?v}'
        with ThreadPoolExecutor(1) as pool:
            try:
                call=pool.submit(query,live_text,1,key="crash-query")
                end=time.monotonic()+12
                with sqlite3.connect(str(state/"catalog.sqlite")) as db:
                    while not db.execute("SELECT 1 FROM jobs WHERE idem='crash-query' AND status='running'").fetchone():
                        assert time.monotonic()<end
                        time.sleep(.05)
                os.kill(int((state/"service.pid").read_text()),signal.SIGKILL)
                try: call.result(timeout=10)
                except subprocess.CalledProcessError: pass
                else: raise AssertionError("Controller did not drop the active HTTP connection")
            finally:
                try: os.kill(rank,signal.SIGCONT)
                except ProcessLookupError: pass
        service("start")
        assert wait("/load_db/?database=demo",{"ready"})["active_version"]==b["version"]
        assert rank_pid(current)!=rank
        stat=Path(f"/proc/{rank}/stat")
        assert not stat.exists() or stat.read_text().split(") ",1)[1].startswith("Z")
        assert request("/query/",{"database":"demo","sparql":live_text},"crash-query",503)["error"]["code"]=="ENGINE_RESTARTED"
        query('SELECT * WHERE {?a <urn:p> ?v}',1)
        # Restoring a changed file set under the same version must not publish it as ready.
        service("stop")
        foreign=current/"graph"/"foreign";foreign.write_text("1 1 1 1 1\n")
        before=(state/"service.log").stat().st_size
        service("start")
        end=time.monotonic()+12
        while "shard inventory changed" not in (state/"service.log").read_text()[before:]:
            assert time.monotonic()<end
            time.sleep(.1)
        assert request("/load_db/?database=demo")["status"]=="recovering"
        foreign.unlink()
        wait("/load_db/?database=demo",{"ready"})
        query(live_text,1)
        assert len(list(sqlite3.connect(str(state/"catalog.sqlite")).execute("SELECT * FROM databases")))==2
        print("curl, SELECT bindings, aggregate counts, concurrent queries, hot graph reuse, idempotency, snapshot import, restart and recovery passed",
              flush=True)
    finally:
        service("stop",False)
    assert service("status",False).returncode==3
    env["PSPARQL_MAX_DATABASES"]="1"
    assert service("start",False).returncode!=0
    assert "Set PSPARQL_MAX_DATABASES to at least 2" in (state/"service.log").read_text()
    assert service("status",False).returncode==3


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="psparql-http-test-") as name:
        test(Path(name))
