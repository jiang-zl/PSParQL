#pragma once

#include "GMatchWorker.h"
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>

namespace resident {
using Triple = std::array<int, 3>;
constexpr int max_patterns = 128;

// Rank zero connects to a private listener owned by the launching daemon.
// All other ranks receive the same commands through MPI.
class Control {
  FILE *input = nullptr;
  bool line(std::string &s) {
    char buffer[256];
    if (!std::fgets(buffer, sizeof(buffer), input)) return false;
    const char *end = std::strchr(buffer, '\n');
    if (!end) return false;
    s.assign(buffer, static_cast<size_t>(end - buffer));
    return true;
  }
public:
  ~Control() { if (input) std::fclose(input); }
  bool open(const char *path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof(addr.sun_path)) return false;
    std::strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
      input = fdopen(fd, "r");
    if (!input) close(fd);
    return input != nullptr;
  }
  bool reply(const std::string &message) {
    const std::string bytes = message + "\n";
    for (size_t sent = 0; sent < bytes.size();) {
      ssize_t n = send(fileno(input), bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }
  int request(std::string &key, std::vector<Triple> &triples) {
    std::string s, op, extra;
    if (!line(s) || s == "QUIT") return 0;
    std::istringstream header(s);
    int count;
    if (!(header >> op >> key >> count) || op != "QUERY" || key.size() > 15 ||
        count < 1 || count > max_patterns || (header >> extra)) {
      reply("ERROR INVALID_REQUEST");
      return 0; // Without a valid length we cannot find the next frame.
    }
    bool valid = true;
    triples.resize(count);
    for (auto &t : triples) {
      if (!line(s)) return 0;
      std::istringstream fields(s);
      if (!(fields >> t[0] >> t[1] >> t[2]) || (fields >> extra)) valid = false;
    }
    return valid ? count : -1;
  }
};

class Scratch {
  std::string directory;
public:
  Scratch() {
    char name[] = "/tmp/psparql-worker-XXXXXX";
    if (mkdtemp(name)) directory = name;
  }
  const std::string &path() const { return directory; }
  ~Scratch() {
    if (directory.empty()) return;
    DIR *d = opendir(directory.c_str());
    if (!d) return;
    while (dirent *entry = readdir(d)) {
      if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
      unlinkat(dirfd(d), entry->d_name, 0);
    }
    closedir(d);
    rmdir(directory.c_str());
  }
};

inline std::string count(GMatchWorker::GraphPartition &data, const query_domain::PredicateIndex &index,
                         int threads, const std::string &scratch, const std::string &key,
                         const std::vector<Triple> &triples) {
  edge_run::programs.clear();
  edge_run::auto_root = edge_run::selected_empty = false;
  if (edge_run::stats) {
    for (auto &value : edge_run::local) value = 0;
    for (auto &value : edge_run::totals) value = 0;
    edge_run::rank_max_task_triples = edge_run::rank_max_preparation_triples = 0;
    edge_run::rank_footprint = {};
  }
  GMatchAgg agg;
  GMatchWorker worker(threads, data, scratch);
  worker.setAggregator(&agg);
  if (!worker.prepare_resident_query(triples, key, index)) return "ERROR UNSUPPORTED_QUERY";
  bool valid_count = worker.execute_queries();
  edge_run::finish_footprints();
  edge_run::report(_my_rank);
  if (!valid_count) return "ERROR COUNT_OVERFLOW";
  const auto &counts = *static_cast<const GMatchWorker::FinalT *>(global_agg);
  const auto it = counts.find(worker.plan_list_table.begin()->first);
  const int hit = worker.selected_profile();
  const char *mode = edge_run::selected_empty ? "empty" :
                     edge_run::mode == edge_run::Auto ? "reuse" : edge_run::mode_names[edge_run::mode];
  return "RESULT " + std::to_string(it == counts.end() ? 0 : it->second) +
         " " + (hit == 1 ? "calibrated" : hit == 2 ? "family" : "general") +
         " " + mode + " " + (hit ? query_profiles::key : "-");
}

inline int serve(const char *exe, const char *data_path, int threads, const char *socket_path) {
  Control control;
  int connected = _my_rank != MASTER_RANK || control.open(socket_path);
  MPI_Bcast(&connected, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
  if (!connected) {
    if (_my_rank == MASTER_RANK) std::fprintf(stderr, "Cannot connect to resident controller at %s\n", socket_path);
    return 2;
  }
  Scratch scratch;
  int ready = !scratch.path().empty() && (_my_rank != MASTER_RANK || dirCheck(data_path) == 0);
  MPI_Allreduce(MPI_IN_PLACE, &ready, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
  if (!ready) {
    if (_my_rank == MASTER_RANK) control.reply("ERROR LOAD_FAILED");
    return 2;
  }
  init_timers();
  query_profiles::start(exe, "");
  GMatchWorker::GraphPartition data;
  query_domain::PredicateIndex index;
  {
    WorkerParams params;
    params.input_path = data_path;
    params.native_dispatcher = false;
    GMatchWorker loader(threads, data, scratch.path());
    loader.load_partitioned_graph(params);
    ready = data.dictionary_ids;
    MPI_Allreduce(MPI_IN_PLACE, &ready, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (!ready) {
      if (_my_rank == MASTER_RANK) control.reply("ERROR INVALID_GRAPH");
      return 2;
    }
    index.build(data.rows);
    unsigned long long local[] = {static_cast<unsigned long long>(loader.loaded_graph_files), data.rows.size()};
    unsigned long long total[2]{};
    MPI_Reduce(local, total, 2, MPI_UNSIGNED_LONG_LONG, MPI_SUM, MASTER_RANK, MPI_COMM_WORLD);
    if (_my_rank == MASTER_RANK)
      std::fprintf(stderr, "RESIDENT_GRAPH files_opened=%llu partition_passes=%d vertices=%llu ranks=%d pid=%ld\n",
                   total[0], loader.partition_passes, total[1], _num_workers, static_cast<long>(getpid()));
  }
  worker_barrier();
  bool running = _my_rank != MASTER_RANK || control.reply("READY");
  for (;;) {
    int n = 0;
    char key_buffer[16]{};
    std::vector<Triple> triples;
    if (_my_rank == MASTER_RANK && running) {
      std::string key;
      n = control.request(key, triples);
      if (n > 0) std::strcpy(key_buffer, key.c_str());
    }
    MPI_Bcast(&n, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
    if (n == 0) break;
    if (n < 0) {
      if (_my_rank == MASTER_RANK) running = control.reply("ERROR INVALID_REQUEST");
      continue;
    }
    MPI_Bcast(key_buffer, sizeof(key_buffer), MPI_CHAR, MASTER_RANK, MPI_COMM_WORLD);
    triples.resize(n);
    static_assert(sizeof(Triple) == 3 * sizeof(int), "MPI triple layout");
    MPI_Bcast(triples.data(), 3 * n, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
    auto result = count(data, index, threads, scratch.path(), key_buffer, triples);
    if (_my_rank == MASTER_RANK) running = control.reply(result);
  }
  return 0;
}
}
