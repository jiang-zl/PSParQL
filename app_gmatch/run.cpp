//########################################################################
//## Copyright 2018 Da Yan http://www.cs.uab.edu/yanda
//##
//## Licensed under the Apache License, Version 2.0 (the "License");
//## you may not use this file except in compliance with the License.
//## You may obtain a copy of the License at
//##
//## //http://www.apache.org/licenses/LICENSE-2.0
//##
//## Unless required by applicable law or agreed to in writing, software
//## distributed under the License is distributed on an "AS IS" BASIS,
//## WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//## See the License for the specific language governing permissions and
//## limitations under the License.
//########################################################################


#include "comm-struct.h"
#include "subg-dev.h"
#include "GMatchTrimmer.h"
#include "GMatchAgg.h"
#include "GMatchWorker.h"
#include "ResidentSession.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void configure_statistics()
{
    int collect = getenv("PSPARQL_STATS") && !strcmp(getenv("PSPARQL_STATS"), "1");
    MPI_Bcast(&collect, 1, MPI_INT, 0, MPI_COMM_WORLD);
    const char *scope = getenv("PSPARQL_FOOTPRINT");
    int footprint = scope && !strcmp(scope, "1") ? 2 : (scope && !strcmp(scope, "tasks"));
    MPI_Bcast(&footprint, 1, MPI_INT, 0, MPI_COMM_WORLD);
    edge_run::footprints = footprint != 0;
    edge_run::global_footprint = footprint == 2;
    edge_run::stats = collect || footprint;
}

int main(int argc, char *argv[])
{
    init_worker(&argc, &argv);
    const bool serve = argc > 1 && !std::strcmp(argv[1], "--serve");
    const bool check_profile = argc > 1 && !std::strcmp(argv[1], "--check-profile");
    if (argc < 4 || argc > 6 || (serve && argc != 5) || (check_profile && argc != 4) || atoi(argv[3]) < 1) {
        if (!_my_rank) {
            std::fprintf(stderr, "usage: run DATA QUERY THREADS [MODE] [batch size 1..4096]\n"
                                 "       run --serve DATA THREADS SOCKET_PATH\n"
                                 "       run --check-profile QUERY THREADS\nModes:");
            for (const char *name : edge_run::mode_names) std::fprintf(stderr, " %s", name);
            std::fputc('\n', stderr);
        }
        worker_finalize();
        return 2;
    }
    if (serve) {
        configure_statistics();
        int status = resident::serve(argv[0], argv[2], atoi(argv[3]), argv[4]);
        worker_finalize();
        return status;
    }
    if (argc == 4) query_profiles::start(argv[0], argv[2]);
    if (check_profile) {
        int status;
        {
            GMatchWorker worker(atoi(argv[3]));
            status = worker.check_profile(argv[2]);
        }
        worker_finalize();
        return status;
    }
    if (!edge_run::read_grouping_control(argc == 4)) {
        worker_finalize();
        return 2;
    }
    if (argc >= 5) {
        int i = 0;
        while (i < edge_run::ModeCount && strcmp(argv[4], edge_run::mode_names[i])) ++i;
        if (i == edge_run::ModeCount) {
            if (!_my_rank) fprintf(stderr, "Unknown query mode: %s\n", argv[4]);
            worker_finalize();
            return 2;
        }
        edge_run::mode = static_cast<edge_run::Mode>(i);
    }
    if (argc == 6) edge_run::batch = atoi(argv[5]);
    if (edge_run::batch < 1 || edge_run::batch > 4096) {
        if (!_my_rank) fprintf(stderr, "Batch size must be 1..4096\n");
        worker_finalize();
        return 2;
    }
    configure_statistics();
    WorkerParams param;
    param.input_path = argv[1]; // the path of data graph in HDFS
    param.query_graph_path = argv[2]; // the path of query graph in HDFS
    int thread_num = atoi(argv[3]); // number of threads per process
    // cout << "-------------------------------" << endl;
    // cout << "\nthe path of data graph in HDFS: " << param.input_path
    //      << "\nthe path of query graph in HDFS: " << param.query_graph_path
    //      << "\nnumber of threads per process: " << thread_num << endl;
    param.force_write = true;
    param.native_dispatcher = false;
    //------
    bool ok;
    {
        GMatchAgg aggregator;
        GMatchWorker worker(thread_num);
        worker.setAggregator(&aggregator);
        ok = worker.run(param);
        edge_run::finish_footprints();
        edge_run::report(_my_rank);
    }
    worker_finalize();
    return ok ? 0 : 2;
}
