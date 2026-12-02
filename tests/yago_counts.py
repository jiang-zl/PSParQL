"""Exercise the YAGO count plans with an MPI binary built against benchmarks/local_hdfs."""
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


def check_plans(binary, mpiexec, ranks):
    # Arbitrary predicate IDs (including zero), nonconsecutive variable IDs,
    # repeated names/cities, RDF self links, and actors on different owners.
    acted, preferred, birth, advisor, given, family, spouse = 0, 39, 53, 17, 67, 23, 81
    person, peer, city, first, last, partner = -11, -92, -47, -35, -80, -9
    base = [(person, advisor, peer), (peer, birth, city), (person, birth, city),
            (person, given, first), (person, family, last)]
    q2 = base + [(person, spouse, partner), (partner, birth, city)]
    q3 = [(person, acted, city), (peer, acted, city), (person, preferred, first), (peer, preferred, last)]
    q4 = [(person, spouse, peer), (person, birth, city), (peer, birth, city),
          (person, preferred, first), (peer, preferred, last)]
    facts = [(x, birth, c) for x in (1, 2, 3) for c in (100, 101)]
    facts += [(1, advisor, 2), (1, advisor, 1), (1, spouse, 3), (1, spouse, 1),
              (2, spouse, 3), (1, given, 70), (1, given, 71), (1, family, 72)]
    facts += [(x, preferred, 70) for x in (1, 2, 3)] + [(1, preferred, 71)]
    facts += [(x, acted, 100) for x in (1, 2, 3, 4)] + [(2, acted, 101)]
    registry = (REPO / "app_gmatch/run.profiles").read_text().splitlines()
    rows = [r for r in registry if r.startswith("YAGO_") and r.split()[-2:] == ["12", "4"]]

    with TemporaryDirectory() as temp:
        work = Path(temp)
        data = work / "splits"
        data.mkdir()
        # Repeat facts across files and split the same term's adjacency across readers.
        for i in range(3):
            (data / f"part-{i}").write_text(adjacency(facts[i::3] + [facts[0], facts[-1]]))
        config = work / "profiles"
        env = dict(os.environ, PSPARQL_QUERY_PROFILES=str(config), PSPARQL_FOOTPRINT="1")
        for variable in ("PSPARQL_ABLATION", "PSPARQL_ABLATION_BATCH", "PSPARQL_TEST_FS"):
            env.pop(variable, None)
        config.write_text("\n".join(rows) + "\n")

        def check(number, pattern, mode, explicit=False, center=None):
            path = work / f"YAGO_Q{number}.txt"
            path.write_text(adjacency(reversed(pattern)))
            cmd = [mpiexec, "-l", "-n", str(ranks), str(binary), str(data), str(path), "4"]
            if explicit:
                cmd += ["yago-actor" if mode == "root" else mode, "1"]
            proc = subprocess.run(cmd, cwd=work, env=env, capture_output=True, text=True, timeout=60)
            log = rank_zero_output(proc.stdout) + "\n" + rank_zero_output(proc.stderr)
            count = re.findall(r"number of matching results for query is:\s*(\d+)", log)
            expected = sum(oracle(facts, pattern).values())
            selected = "fallback=root" if mode == "root" else f"mode={mode} center="
            if center is not None:
                selected += str(center) + "\n"
            if proc.returncode or count != [str(expected)] or "QUERY_EXECUTION " + selected not in log:
                raise AssertionError(f"Q{number} {mode}, expected {expected}\n{log}")
            if mode == "yago-actor" and "task_rdf_footprint_collected=0" not in log:
                raise AssertionError(log)
            print(f"Q{number} {mode}: {expected}")

        check(1, base, "yago-city-first")
        check(1, base, "yago-names-first", explicit=True)
        check(2, q2, "yago-fused")
        check(3, q3, "yago-actor")
        check(4, q4, "yago-fused", center=peer)
        config.write_text(config.read_text().replace(" object yago-fused ", " subject yago-fused "))
        check(4, q4, "yago-fused", center=person)
        check(3, q3[:-1], "root", explicit=True)
        check(2, [(a, 107 if p == spouse else p, b) for a, p, b in q2], "yago-fused")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--mpiexec", default="mpiexec")
    parser.add_argument("--ranks", type=int, default=3)
    args = parser.parse_args()
    check_plans(args.binary.resolve(), args.mpiexec, args.ranks)
