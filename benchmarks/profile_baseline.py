"""Export either deployment baseline with workload counters and the cluster wrapper."""
from pathlib import Path
import argparse
import shutil
import subprocess
import tarfile


def insert(path, old, new):
    text=path.read_text()
    if text.count(old)!=1:
        raise RuntimeError(f"observer site changed in {path}")
    path.write_text(text.replace(old,new))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("empty_directory",type=Path)
    parser.add_argument("--revision", choices=("4079ce5", "17b9ba8"), default="4079ce5")
    args=parser.parse_args()
    target=args.empty_directory.resolve()
    target.mkdir(parents=True,exist_ok=True)
    if any(target.iterdir()): raise ValueError("export directory must be empty")
    repo=Path(__file__).resolve().parents[1]
    with subprocess.Popen(["git","archive",args.revision],
                          cwd=repo,stdout=subprocess.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout,mode="r|") as archive:
            archive.extractall(target)
        if proc.wait(): raise RuntimeError("baseline export failed")
    for f in ["system/util/query_stats.h","app_gmatch/GraphCensus.h","app_gmatch/QueryExchange.h"]:
        shutil.copyfile(repo/f,target/f)
    app=target/"app_gmatch"
    wrapper = repo / "app_gmatch/run_psparql.sh"
    if wrapper.is_file():
        shutil.copy2(wrapper, app / wrapper.name)
    if args.revision == "17b9ba8":
        # Keep the released execution modes; only add the task-local census.
        stats = target / "system/util/query_stats.h"
        insert(stats, "Reuse, Balanced, Auto", "Reuse, Auto")
        insert(stats, '"balanced", "auto"', '"auto"')
        insert(app/"run.cpp",
               'int footprint = getenv("PSPARQL_FOOTPRINT") && !strcmp(getenv("PSPARQL_FOOTPRINT"), "1");',
               'const char *scope = getenv("PSPARQL_FOOTPRINT");\n'
               '    int footprint = scope && !strcmp(scope, "1") ? 2 : (scope && !strcmp(scope, "tasks"));')
        insert(app/"run.cpp", "edge_run::footprints = footprint;",
               "edge_run::footprints = footprint != 0;\n    edge_run::global_footprint = footprint == 2;")
        return
    insert(target/"system/util/global.h","#include <mpi.h>",'#include <mpi.h>\n#include "query_stats.h"')
    insert(app/"GMatchComper.h",'#include "graph_matching.h"','#include "graph_matching.h"\n#include "GraphCensus.h"')
    site='    graph_matching_root(order.find(root)->second, graph, binding, counts[root], states.find(root)->second);'
    insert(app/"GMatchComper.h",site,site+'''
    edge_run::add(edge_run::Seeds, graph.roots.size());
    edge_run::add(edge_run::Groups);
    edge_run::add(edge_run::JoinedGroups, graph.roots.size() > 1);
    edge_run::record(graph);
    edge_run::flush();''')
    insert(app/"graph_matching.h",'    for (const AdjItem &edge : source.adj)',
           '    edge_run::add(edge_run::ListBuilds);\n    edge_run::add(edge_run::ScanItems,source.adj.size());\n    for (const AdjItem &edge : source.adj)')
    insert(app/"graph_matching.h",'  else if (!lists.empty())\n    leapfrog_join(lists, result);','  else if (!lists.empty()) { edge_run::add(edge_run::Intersections); leapfrog_join(lists, result); }')
    for m in ('m0','m1'):
        site='          MPI_Send('+m+'->get_buf()'
        insert(target/"system/subgraph/RespQueue.h",site,'          edge_run::totals[edge_run::ResponseBytes] += '+m+'->size();\n'+site)
    insert(app/"run.cpp",'    WorkerParams param;', '''    edge_run::mode = edge_run::Root;
    edge_run::stats = true;
    edge_run::footprints = true;
    int task_scope = !_my_rank && getenv("PSPARQL_FOOTPRINT") && !strcmp(getenv("PSPARQL_FOOTPRINT"), "tasks");
    MPI_Bcast(&task_scope, 1, MPI_INT, 0, MPI_COMM_WORLD);
    edge_run::global_footprint = !task_scope;
    WorkerParams param;''')
    insert(app/"run.cpp",'    worker_finalize();','    edge_run::finish_footprints();\n    edge_run::report(_my_rank);\n    worker_finalize();')


if __name__=="__main__": main()
