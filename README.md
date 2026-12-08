# PSParQL: Parallel SPARQL Query Processing

We study how to exploit the inherent parallelism of parallel computing systems for intraquery parallelism during subgraph query processing over large graphs. Different from widely used hash-based parallelism techniques, we utilize and extend locality sensitive hashing based on the structures of subgraph queries to merge multiple tasks during a single subgraph query processing or multiple subgraph queries. 



## Prerequisities

- Linux
- GCC 4.8.5 or higher version
- MPICH3
- JDK 7 or higher version
- Hadoop 2.7.7 or higher version



## Data Format

The data input into the program needs to be in adjacency list format, as follows:

```
vertex-ID label \t  neighbor1-ID  neighbor1-label  neighbor1-edge-label  neighbor2-ID  neighbor2-label  neighbor2-edge-label  neighbor3-ID   neighbor3-label   neighbor3-edge-label...
```

If you need to input multiple query graphs, please put multiple query graphs in one file. The id of the vertex of each query graph must be unique, and the query graphs are separated by blank lines. **In the query graph file, please use CRLF for line breaks.**

Sample/data_graph:

```
0 0	1 2 1 2 1 1 11 2 1
1 2	2 1 1 3 1 1
2 1	11 2 1
3 1	6 2 1
4 3	3 1 1
5 0	1 2 1 3 1 1 6 2 1
6 2	7 1 1 12 1 1 4 3 1
8 3	7 1 1
9 3	7 1 1
10 1	6 2 1
11 2	7 1 1
13 2	12 1 1
14 3	12 1 2
15 0	6 2 1 10 1 1
```

Sample/query_graph:

```
0 0	1 2 1 2 1 1
1 2	3 1 1
2 1	1 2 1
4 3	3 1 1
```


## RDF conversion and counting

The standalone converter uses Raptor 2 (development headers and library).
Compile it once and convert the data and its queries together so that constants
and predicates share one dictionary. Input is one triple per line. Query
patterns can use variables in subject and object positions and fixed predicates.
Extract the triple patterns from the SPARQL WHERE block before conversion.

```sh
c++ -O2 -std=c++11 data_proc/data_proc.cpp -o data_proc/data_proc $(pkg-config --cflags --libs raptor2)
data_proc/data_proc data.nt data.adj q1.patterns q1.adj q2.patterns q2.adj
```

With no arguments the converter uses the original YAGO2 filenames. Each
distinct directed RDF triple is kept once. Parallel predicates and reciprocal
edges remain distinct. The matcher counts complete BGP bindings, including
bindings in which two variables refer to the same RDF term. For SELECT without
DISTINCT this preserves the number of projected rows.

## Configuration

In the `ydhdfs2.h` file in the `$PSP_PATH/system/util` (**$PSP_PATH** is the root directory of the project), you need to specify the hostname and port of the master machine (aka NameNode) of the Hadoop cluster. 

```c++
// $PSP_PATH/system/util/ydhdfs2.h
hdfsBuilderSetNameNode(bld, "master"); // master machine's hostname, default is master
hdfsBuilderSetNameNodePort(bld, 9000); // port, default is 9000
```



## Compile

In the root directory of the project, execute the following command, you can get an executable file `run`.

```shell
cd app_gmatch
make
```



## Run

Before running the code, please check the following:

- All prerequisites have been met
- The `ydhdfs2.h` file has been updated with your master machine’s hostname, port
- Data graph and query graph have been converted into adjacency list format
- The data graph and query graph have been uploaded to HDFS
- All executable files have been sent to each machine in the cluster (if you want to run on multiple machines )

### Running on multiple machines

The cluster wrapper accepts the HDFS data file, HDFS query file and number of
compute threads per rank. The following commands use 12 MPICH ranks and four
compute threads on each rank.

```sh
mpiexec -l -f ~/hosts12 -n 12 ~/PSParQL-revise/app_gmatch/run_psparql.sh /yago2/YAGO2.txt /yago2/YAGO_Q1.txt 4
mpiexec -l -f ~/hosts12 -n 12 ~/PSParQL-revise/app_gmatch/run_psparql.sh /lubm100M/Lubm100M.txt /lubm100M/LUBM_Q1.txt 4
```

Build `app_gmatch/run` once after installing the code, distribute it to the
ranks and keep `run.profiles` beside the executable on rank 0. The wrapper
sets the Hadoop, Java 8 and MPICH environment and forwards the arguments
unchanged. Rank 0 uses the query basename and encoded graph to select a
registered plan, then broadcasts it. Profiles distinguish dataset scale, MPI
rank count and compute-thread count. A familiar query shape can use its
family settings on new data. Unregistered queries compare the global
predicate counts with the actual directional degrees at query constants.
The `QUERY_PROFILE` line identifies the selection.

You can use the `mpiexec` command to run the program on multiple machines, the command is as follows:

```shell
mpiexec -n <N> -f <hosts> ./run <data_graph_path> <query_graph_path> <t>

```

where **N** is the number of machines/processes, **hosts** is the hosts file, **data_graph_path** is the HDFS path of the data graph, **query_graph_path** is the HDFS path of the query graph, and **t** is the number of threads per machine/process.

### Running on a single machine

If you only want to test on a single machine, you can execute the following command:

```shell
./run <data_graph_path> <query_graph_path> <t>
```

### Update a running installation

On the MPI coordinator, the updater fast-forwards the checkout from GitHub
`master`, builds the C++ engine and verifies deployment on the configured
ranks. Restart the HTTP service to load the updated API and reopen its snapshots.

```bash
PSPARQL_REPO="$PWD" bash scripts/update_cluster.sh &&
  bash HTTP-API/service.sh restart
```

Keep the existing HTTP state directory and HDFS snapshot root. A published
database can be queried again once its status is `ready`.
[HTTP API and initial setup](HTTP-API/README.md) · [Web workbench](https://github.com/jiang-zl/web-PSPARQL)

If your old updater still targets `revise`, run the updater from the fetched
`master` once to bring that checkout forward.

```bash
git fetch origin refs/heads/master:refs/remotes/origin/master &&
  PSPARQL_REPO="$PWD" bash <(git show origin/master:scripts/update_cluster.sh) &&
  bash HTTP-API/service.sh restart
```

## Single-query edge grouping

The three-argument invocation selects a plan using the query filename and
`run.profiles` beside the executable. A fourth argument selects a strategy
explicitly and a fifth sets the maximum seeds per task
(default 4096). All ranks in one job must use the same executable and arguments.

| Mode | Seed and grouping |
| --- | --- |
| `root` | Root-task execution from the previous revise version. |
| `edge` | One task per distinct ordered binding of the initial directed query edge. |
| `endpoint`, `random` | Batch by the first bound endpoint or shuffle edges into bounded batches. |
| `balanced` | Fill fixed-size batches of qualified edges across rank boundaries and distribute whole batches round-robin. |
| `plain` | Hash the two endpoints' complete neighbor sets. |
| `full` | WISE-style QPMH. A separate MinHash coordinate for each endpoint, direction and required property. |
| `residual` | Use only property groups needed by later query roles. |
| `reuse` | Choose the most expensive remaining property slice by estimated scan/extension work and use two MinHash coordinates for it. |
| `auto` | Use reuse grouping when the first routed window contains at least 64 seeds and the estimated batch count is less than half the seed count. Otherwise run the root plan. Multi-query inputs and queries fully covered by their seed use the root path in auto mode. |

Edge seeds are routed between ranks in windows. Equal sketches can join the
same pending group across windows. Full groups are split at the batch limit;
a rank also flushes partial groups at 32768 pending seeds. The original pull
cache, compute threads and disk/steal transport execute the batches. Within a
batch, exact role projections, identical anchor rows and suffix counts can be
shared. Trace builds enumerate every binding. The counting fast path multiplies
a terminal role's cardinality only when all its constraints depend exclusively
on the fixed seed, retaining SPARQL row multiplicity.

Set `PSPARQL_STATS=1` on the launching rank for aggregate counters.
`PSPARQL_FOOTPRINT=tasks` measures per-task vertices, triples and the maximum
retained triples without building the global union. Use `PSPARQL_ABLATION` to
change only the grouping after runtime plan selection. `single`, `balanced`,
`full`, `reuse`, `shuffle-full` and `shuffle-reuse` use the same starting edge,
direction, filters and matching order. `hash` is an additional unsketched
control. `PSPARQL_ABLATION_BATCH` sets a common ceiling for the controls.
`PSPARQL_FOOTPRINT=1` additionally takes an exact census of vertices and
directed triples retained in each task; enable this on small diagnostic runs.
The excess of total copies over global distinct items measures cross-task
duplication. A build with `CXXFLAGS=-DPSPARQL_TRACE_BINDINGS` emits complete
bindings for small diagnostics. Use the same binary on every MPI rank.
