"""Compare fixed-plan grouping controls through the cluster's normal MPI wrapper."""
import argparse
import csv
import json
import os
from pathlib import Path
import random
import re
import shlex
import subprocess
import tempfile
import time

from mpi_output import rank_zero_output


DATASETS = {
    "LUBM": ("/lubm100M/Lubm100M.txt", "/lubm100M", 7),
    "YAGO": ("/yago2/YAGO2.txt", "/yago2", 4),
}
CONTROLS = ("single", "hash", "balanced", "full", "shuffle-full", "reuse", "shuffle-reuse")
COUNTERS = (
    "seeds", "groups", "multi_seed_groups", "scan_items", "summary_items",
    "list_builds", "intersections", "memo_hits", "triple_copies", "max_task_triples",
    "summary_bytes", "route_bytes", "response_bytes",
)


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mpiexec", default="mpiexec")
    parser.add_argument("--hosts", type=Path, default=Path.home() / "hosts12")
    parser.add_argument("--wrapper", type=Path,
                        default=Path.home() / "PSParQL-revise/app_gmatch/run_psparql.sh")
    parser.add_argument("--old-wrapper", type=Path, help="4079ce5 installation")
    parser.add_argument("--current-wrapper", type=Path, help="17b9ba8 installation")
    parser.add_argument("--ranks", type=int, default=12)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--queries", nargs="+", default=["YAGO_Q1", "LUBM_Q1"])
    parser.add_argument("--arms", nargs="+", choices=("profile", *CONTROLS),
                        default=["profile", "single", "balanced", "full", "shuffle-full"])
    parser.add_argument("--batch", type=int, metavar="1..4096",
                        help="control batch ceiling; default uses the profile ceiling, or 4096 for single-edge execution")
    parser.add_argument("--timing-repeats", type=int, default=0,
                        help="extra paired timing runs of the new wrapper with diagnostics disabled")
    parser.add_argument("--expected", type=Path, help='independent counts as JSON, e.g. {"LUBM_Q1": 264}')
    parser.add_argument("--out", type=Path, default=Path.cwd(),
                        help="directory in which to create a fresh log directory")
    args = parser.parse_args()
    if min(args.ranks, args.threads) < 1:
        parser.error("--ranks and --threads must be positive")
    if args.batch is not None and not 1 <= args.batch <= 4096:
        parser.error("--batch must be in 1..4096")
    if args.timing_repeats < 0:
        parser.error("--timing-repeats must be nonnegative")
    for query in args.queries:
        match = re.fullmatch(r"(LUBM|YAGO)_Q([1-9])", query)
        if not match or int(match[2]) > DATASETS[match[1]][2]:
            parser.error(f"unknown benchmark query {query}")
    return args


def execute(args, directory, query, arm, wrapper, cap, timing_round=None):
    data, query_dir, _ = DATASETS[query.split("_")[0]]
    command = [args.mpiexec, "-l", "-f", str(args.hosts.expanduser().absolute()),
               "-n", str(args.ranks), str(wrapper.expanduser().absolute()), data,
               f"{query_dir}/{query}.txt", str(args.threads)]
    env = os.environ.copy()
    env.update(PSPARQL_STATS="1" if timing_round is None else "0",
               PSPARQL_FOOTPRINT="tasks" if timing_round is None else "0")
    env.pop("PSPARQL_ABLATION", None)
    env.pop("PSPARQL_ABLATION_BATCH", None)
    if arm in CONTROLS:
        env.update(PSPARQL_ABLATION=arm, PSPARQL_ABLATION_BATCH=str(cap))
    suffix = "" if timing_round is None else f"-timing-{timing_round}"
    log = directory / f"{query}-{arm}{suffix}.log"
    print(query, arm, shlex.join(command), flush=True)
    with log.open("w") as output:
        started = time.perf_counter()
        result = subprocess.run(command, env=env, stdout=output, stderr=subprocess.STDOUT)
        wall = time.perf_counter() - started
    lines = rank_zero_output(log.read_text(errors="replace"))
    counts = re.findall(r"number of matching results for query is:\s*(\d+)", lines)
    if result.returncode or len(counts) != 1:
        raise RuntimeError(f"{arm} failed or gave an ambiguous count. See {log}")
    return lines, log, int(counts[0]), wall


def measure(args, directory, query, arm, wrapper, cap):
    lines, log, count, _ = execute(args, directory, query, arm, wrapper, cap)
    metrics = re.search(r"PSPARQL_METRICS ([^\r\n]+)", lines)
    stats = dict(re.findall(r"(\w+)=([\w-]+)", metrics[1])) if metrics else {}
    legacy = arm in ("old", "current")
    required = set(COUNTERS)
    if legacy:
        required.discard("max_task_triples")
    if (stats or not legacy) and not required.issubset(stats):
        missing = ", ".join(sorted(required - stats.keys()))
        raise RuntimeError(f"Missing measurement counters ({missing}). See {log}")
    profile = re.search(r"QUERY_PROFILE (\S+) mode=\S+ batch=(\d+)", lines)
    edge_plan = re.search(r"EDGE_PLAN (first=.*? roles=\S+) grouping=(\S+) batch=(\d+) shuffle=(\d)", lines)
    if arm in CONTROLS:
        mode = {"single": "edge", "hash": "random", "shuffle-full": "full",
                "shuffle-reuse": "reuse"}.get(arm, arm)
        if (not edge_plan or edge_plan[2] != mode or int(edge_plan[3]) != cap
                or int(edge_plan[4]) != int(arm.startswith("shuffle-"))):
            raise RuntimeError(f"The requested fixed-plan control was not executed. See {log}")
    row = {"query": query, "arm": arm, "answer": count, "mode": stats.get("selected"),
           "profile": profile[1] if profile else None,
           "batch": int(edge_plan[3]) if edge_plan else None,
           "edge_plan": edge_plan[1] if edge_plan else None}
    row.update({key: int(stats[key]) if key in stats else None for key in COUNTERS})
    # An unmodified 17b9ba8 binary ignores the tasks-only census option.
    if "max_task_triples" not in stats:
        row["triple_copies"] = None
    if stats.get("task_rdf_footprint_collected") == "0":
        row["triple_copies"] = row["max_task_triples"] = None
    row["bindings_combined"] = row["seeds"] - row["groups"] if row["groups"] is not None else None
    row["scan_plus_signature"] = (row["scan_items"] + row["summary_items"]
                                  if row["scan_items"] is not None and row["summary_items"] is not None else None)
    return row, int(profile[2]) if profile else None


def time_controls(args, output, query, reference, cap):
    methods = list(dict.fromkeys(args.arms))
    rng = random.Random(71)
    path = output / "timings.tsv"
    with path.open("a") as table:
        writer = csv.writer(table, delimiter="\t", lineterminator="\n")
        if table.tell() == 0:
            writer.writerow(("query", "round", "arm", "answer", "task_seconds", "wall_seconds"))
        for trial in range(args.timing_repeats):
            rng.shuffle(methods)
            for arm in methods:
                lines, log, count, wall = execute(args, output, query, arm, args.wrapper, cap, trial)
                timer = re.search(r"Task Time\s*:\s*([\d.]+)", lines)
                if count != reference or timer is None or "PSPARQL_METRICS" in lines:
                    raise RuntimeError(f"Invalid timing or unexpected instrumentation. See {log}")
                writer.writerow((query, trial, arm, count, timer[1], round(wall, 6)))
                table.flush()


def main():
    args = arguments()
    expected = json.loads(args.expected.read_text()) if args.expected else {}
    if args.expected and any(query not in expected for query in args.queries):
        raise ValueError("The reference count file must cover every requested query")
    args.out.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="psparql-ablation-", dir=args.out)).resolve()
    print(f"Results in {output}", flush=True)
    wrappers = {}
    if args.old_wrapper:
        wrappers["old"] = args.old_wrapper
    if args.current_wrapper:
        wrappers["current"] = args.current_wrapper
    # Measure the normal invocation first so controls can inherit its bucket ceiling.
    if "profile" in args.arms:
        wrappers["profile"] = args.wrapper
    wrappers.update({arm: args.wrapper for arm in args.arms if arm in CONTROLS})
    with (output / "results.tsv").open("w") as table:
        writer = None
        for query in dict.fromkeys(args.queries):
            reference = expected.get(query)
            control_plan = None
            groups = {}
            cap = args.batch or 4096
            for arm, wrapper in wrappers.items():
                row, profile_cap = measure(args, output, query, arm, wrapper, cap)
                row["answer_check"] = "external_reference" if query in expected else "agreement_only"
                if reference is None:
                    reference = row["answer"]
                if row["answer"] != reference:
                    raise RuntimeError(f"{query} {arm} returned {row['answer']}, expected {reference}")
                if arm == "profile" and args.batch is None and profile_cap and profile_cap > 1:
                    cap = profile_cap
                if arm in CONTROLS:
                    key = (row["edge_plan"], row["seeds"])
                    if control_plan is not None and key != control_plan:
                        raise RuntimeError(f"{query} changed plan or candidate count between controls")
                    control_plan = key
                    groups[arm] = (row["groups"], row["multi_seed_groups"])
                if writer is None:
                    writer = csv.DictWriter(table, row, delimiter="\t", lineterminator="\n")
                    writer.writeheader()
                writer.writerow(row)
                table.flush()
            for method in ("full", "reuse"):
                if method in groups and "shuffle-" + method in groups and groups[method] != groups["shuffle-" + method]:
                    raise RuntimeError(f"{query}: shuffled group counts differ from {method}")
            if args.timing_repeats:
                time_controls(args, output, query, reference, cap)


if __name__ == "__main__":
    main()
