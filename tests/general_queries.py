"""Check the three-argument general planner with a local-HDFS MPI build."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from rdf_counts import adjacency, oracle

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "benchmarks"))
from mpi_output import rank_zero_output


def plans():
    facts = [(1, 11, 2), (1, 11, 3), (2, 11, 2), (3, 11, 4),
             (1, 17, 0), (2, 17, 0), (3, 17, 9), (0, 17, 0),
             (2, 31, 5), (3, 31, 6), (5, 43, 1), (6, 43, 1), (6, 43, 2)]
    facts += [(100 + x, 71 + x, 101 + x) for x in range(6)]
    facts += [(i, 90, i + 1) for i in range(400, 430)]
    cases = [
        ("variable-star", [(-1, 11, -2), (-1, 11, -3), (-1, 17, -4)], "star"),
        ("same-channel", [(-1, 11, -2), (-1, 11, -3), (-1, 17, 0)], "star"),
        ("fixed-center", [(1, 11, -1), (1, 17, -2)], "star"),
        ("ground", [(0, 17, 0), (1, 17, 0)], None),
        ("one-edge", [(-1, 11, -2)], "star"),
        ("short-chain", [(-1, 11, -2), (-2, 31, -3), (-3, 43, -4)], "pivot"),
        ("triangle", [(-1, 11, -2), (-2, 31, -3), (-3, 43, -1)], "reduced-pivot"),
        ("six-steps", [(-i, 70 + i, -i - 1) for i in range(1, 7)], "endpoint"),
        ("self", [(-1, 11, -1)], "endpoint"),
        ("opposite", [(-1, 11, -2), (-2, 11, -1)], "endpoint"),
        ("predicate-absent", [(-1, 999, -2)], "empty"),
        ("constant-absent", [(-1, 17, -2), (-1, 17, 400)], "empty"),
        ("YAGO_Q3", [(-1, 11, -2), (-1, 17, -3)], "star"),
    ]
    return facts, cases


def shared_chain():
    # 128 starting edges share one endpoint with the same 256 predecessors.
    facts = [(7000 + i, 51, 5000) for i in range(256)]
    for i in range(128):
        vertex = 11000 + i
        facts.append((5000, 52, vertex))
        for predicate in range(53, 57):
            facts.append((vertex, predicate, vertex + 1000))
            vertex += 1000
    # Make predicate 52 the unique rarest relation.
    facts += [(99000 + p, p, 101000 + p) for p in range(53, 57)]
    pattern = [(-i - 1, 51 + i, -i - 2) for i in range(6)]
    return facts, pattern


def run(binary, mpiexec, ranks):
    facts, cases = plans()
    with TemporaryDirectory() as name:
        work = Path(name)
        data = work / "splits"
        data.mkdir()
        for part in range(3):
            (data / str(part)).write_text(adjacency(facts[part::3] + [facts[0]]))
        env = dict(os.environ, PSPARQL_QUERY_PROFILES=str(REPO / "app_gmatch/run.profiles"), PSPARQL_STATS="1")
        for key in ("PSPARQL_ABLATION", "PSPARQL_ABLATION_BATCH", "PSPARQL_TEST_FS"):
            env.pop(key, None)

        def execute(data_path, path, **options):
            proc = subprocess.run([mpiexec, "-l", "-n", str(ranks), str(binary), str(data_path),
                                   str(path), "2"], env=dict(env, **options), cwd=work,
                                  capture_output=True, text=True, timeout=90)
            log = rank_zero_output(proc.stdout) + "\n" + rank_zero_output(proc.stderr)
            if proc.returncode:
                raise AssertionError(log)
            return log

        for title, pattern, mode in cases:
            path = work / (title + ".txt")
            path.write_text(adjacency(pattern))
            log = execute(data, path)
            expected = sum(oracle(facts, pattern).values())
            counts = re.findall(r"number of matching results for query is:\s*(\d+)", log)
            if counts != [str(expected)] or "source=general" not in log:
                raise AssertionError((title, expected, log))
            if mode and f"selected={mode} " not in log:
                raise AssertionError((title, mode, log))
            # Counts at input include matching copies repeated across files.
            raw = facts + [facts[0]] * 3
            kept = sum(any(p == pred and (s < 0 or s == a) and (o < 0 or o == b) and
                           (s != o or a == b) for s, p, o in pattern) for a, pred, b in raw)
            if f"GENERAL_INPUT read={len(raw)} retained={kept}\n" not in log:
                raise AssertionError((title, kept, log))
            print(title, expected)

        # A batch must retain facts required by either query. The graph reader
        # uses a blank CRLF line between query graphs.
        patterns = [[(-51, 11, -52), (-51, 17, -53)], [(-61, 31, -62), (-62, 43, -63)]]
        path = work / "batch.txt"
        path.write_bytes("\n".join(adjacency(q) for q in patterns).replace("\n", "\r\n").encode())
        log = execute(data, path)
        counts = sorted(map(int, re.findall(r"number of matching results for query is:\s*(\d+)", log)))
        if counts != sorted(sum(oracle(facts, q).values()) for q in patterns) or "GENERAL_INPUT" in log:
            raise AssertionError(log)
        print("query batch", counts)

        # Non-RDF labeled graphs can have multiple vertex IDs with the same fixed label.
        # Finding no row with ID 7 cannot prove that label 7 is absent.
        data_path = work / "labels"
        data_path.write_text("100 7 200 8 11\n101 7 201 8 11\n")
        path = work / "label-lookup.txt"
        path.write_text("7 7 -1 -1 11\n")
        log = execute(data_path, path)
        if re.findall(r"number of matching results for query is:\s*(\d+)", log) != ["2"]:
            raise AssertionError(log)
        print("repeated vertex labels", 2)

        chain, query = shared_chain()
        data_path = work / "shared-graph"
        data_path.write_text(adjacency(chain))
        path = work / "shared-chain.txt"
        path.write_text(adjacency(query))
        for mode, groups, options in [("edge", 128, {"PSPARQL_ABLATION": "single"}), ("reuse", 1, {})]:
            log = execute(data_path, path, **options)
            if (re.findall(r"number of matching results for query is:\s*(\d+)", log) != [str(128 * 256)]
                    or f"selected={mode} seeds=128 groups={groups} " not in log):
                raise AssertionError(log)
            print("shared chain", mode, "tasks", groups, "rows", 128 * 256)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--mpiexec", default="mpiexec")
    parser.add_argument("--ranks", type=int, default=3)
    args = parser.parse_args()
    run(args.binary.resolve(), args.mpiexec, args.ranks)
