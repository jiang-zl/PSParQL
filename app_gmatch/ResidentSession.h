#pragma once

#include "GMatchWorker.h"
#include "ResidentRows.h"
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
    return write(bytes.data(), bytes.size());
  }
  bool write(const char *bytes, size_t length) {
    for (size_t sent = 0; sent < length;) {
      ssize_t n = send(fileno(input), bytes + sent, length - sent, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }
  static bool unsigned_value(const std::string &s, binding_rows::Size &value) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) return false;
    errno = 0;
    value = std::strtoull(s.c_str(), nullptr, 10);
    return errno != ERANGE;
  }
  int request(std::string &key, std::vector<Triple> &triples, int &columns,
              binding_rows::Selection &select) {
    std::string s, op, extra;
    if (!line(s) || s == "QUIT") return 0;
    std::istringstream header(s);
    int count;
    columns = -1;
    if (!(header >> op >> key >> count) || (op != "QUERY" && op != "SELECT") ||
        count < 1 || count > max_patterns || (op == "SELECT" && (!(header >> columns) || columns < 0))) {
      reply("ERROR INVALID_REQUEST");
      return 0; // Without a valid length we cannot find the next frame.
    }
    bool valid = key.size() <= 15;
    if (op == "SELECT") {
      std::string distinct, offset, limit, emit;
      if (!(header >> distinct >> offset >> limit >> emit) ||
          (distinct != "0" && distinct != "1") || (emit != "0" && emit != "1") ||
          !unsigned_value(offset, select.offset) || (limit != "*" && !unsigned_value(limit, select.limit)))
        valid = false;
      select.emit = emit == "1";
      select.distinct = distinct == "1";
      select.limited = limit != "*";
    }
    if (header >> extra) valid = false;
    triples.resize(count);
    for (auto &t : triples) {
      if (!line(s)) return 0;
      std::istringstream fields(s);
      if (!(fields >> t[0] >> t[1] >> t[2]) || (fields >> extra)) valid = false;
    }
    std::set<int> roles;
    if (columns > 0) {
      for (const auto &t : triples) {
        if (t[0] < 0) roles.insert(t[0]);
        if (t[2] < 0) roles.insert(t[2]);
      }
    }
    for (int i = 0; i < columns; ++i) {
      if (!line(s)) return 0;
      std::istringstream fields(s);
      int role;
      if (!(fields >> role) || (fields >> extra) || (role && !roles.count(role))) valid = false;
      else select.columns.push_back(role);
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

struct Result {
  std::string error, plan;
  size_t count;
};
inline Result execute(GMatchWorker::GraphPartition &data, const query_domain::PredicateIndex &index,
                      int threads, const std::string &scratch, const std::string &key,
                      const std::vector<Triple> &triples, bool empty_slice) {
  edge_run::programs.clear();
  edge_run::auto_root = false;
  edge_run::selected_empty = empty_slice;
  if (edge_run::stats) {
    for (auto &value : edge_run::local) value = 0;
    for (auto &value : edge_run::totals) value = 0;
    edge_run::rank_max_task_triples = edge_run::rank_max_preparation_triples = 0;
    edge_run::rank_footprint = {};
  }
  GMatchAgg agg;
  GMatchWorker worker(threads, data, scratch);
  worker.setAggregator(&agg);
  if (!worker.prepare_resident_query(triples, key, index)) return {"ERROR UNSUPPORTED_QUERY", "", 0};
  bool valid_count = worker.execute_queries();
  edge_run::finish_footprints();
  edge_run::report(_my_rank);
  if (!valid_count) return {"ERROR COUNT_OVERFLOW", "", 0};
  const auto &counts = *static_cast<const GMatchWorker::FinalT *>(global_agg);
  const auto it = counts.find(worker.plan_list_table.begin()->first);
  const int hit = worker.selected_profile();
  const char *mode = edge_run::selected_empty ? "empty" :
                     edge_run::mode == edge_run::Auto ? "reuse" : edge_run::mode_names[edge_run::mode];
  std::string plan = hit == 1 ? " calibrated" : hit == 2 ? " family" : " general";
  return {"", plan + " " + mode + " " + (hit ? query_profiles::key : "-"),
          it == counts.end() ? 0 : it->second};
}

inline int configured_threads(int fallback) {
  const char *text = std::getenv("PSPARQL_THREADS_BY_RANK");
  if (!text) return fallback;
  int local = 0;
  for (int rank = 0; rank < _num_workers; ++rank) {
    if (*text < '0' || *text > '9') return 0;
    char *end;
    errno = 0;
    long n = std::strtol(text, &end, 10);
    if (errno || n < 1 || n > std::numeric_limits<int>::max()) return 0;
    if (rank == _my_rank) local = static_cast<int>(n);
    if (rank == _num_workers - 1) return *end == '\0' ? local : 0;
    if (*end != ',') return 0;
    text = end + 1;
  }
  return 0;
}

inline std::string execution_report(int threads) {
  std::string report = "READY";
  int enabled = _my_rank == MASTER_RANK && std::getenv("PSPARQL_REPORT_EXECUTION");
  MPI_Bcast(&enabled, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
  if (!enabled) return report;
  constexpr int width = MPI_MAX_PROCESSOR_NAME + 32;
  std::array<char, width> host{};
  int len = 0;
  MPI_Get_processor_name(host.data(), &len);
  std::snprintf(host.data() + len, width - len, "=%d", threads);
  std::vector<char> placement(_my_rank == MASTER_RANK ? _num_workers * width : 0);
  MPI_Gather(host.data(), width, MPI_CHAR, placement.data(), width, MPI_CHAR, MASTER_RANK, MPI_COMM_WORLD);
  for (size_t i = 0; i < placement.size(); i += width)
    report += " " + std::string(placement.data() + i);
  return report;
}

inline int serve(const char *exe, const char *data_path, int threads, const char *socket_path) {
  Control control;
  int connected = _my_rank != MASTER_RANK || control.open(socket_path);
  MPI_Bcast(&connected, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
  if (!connected) {
    if (_my_rank == MASTER_RANK) std::fprintf(stderr, "Cannot connect to resident controller at %s\n", socket_path);
    return 2;
  }
  threads = configured_threads(threads);
  Scratch scratch;
  int ready = threads > 0 && !scratch.path().empty() && (_my_rank != MASTER_RANK || dirCheck(data_path) == 0);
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
  const auto report = execution_report(threads);
  bool running = _my_rank != MASTER_RANK || control.reply(report);
  for (;;) {
    // Pattern count, projection width (-1 for QUERY), DISTINCT, LIMIT, emit.
    std::array<int, 5> header{{0, -1, 0, 0, 0}};
    int &n = header[0], &columns = header[1];
    char key_buffer[16]{};
    std::vector<Triple> triples;
    binding_rows::Selection select;
    if (_my_rank == MASTER_RANK && running) {
      std::string key;
      n = control.request(key, triples, columns, select);
      if (n > 0) std::strcpy(key_buffer, key.c_str());
      header[2] = select.distinct;
      header[3] = select.limited;
      header[4] = select.emit;
    }
    MPI_Bcast(header.data(), header.size(), MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
    if (n == 0) break;
    if (n < 0) {
      if (_my_rank == MASTER_RANK) running = control.reply("ERROR INVALID_REQUEST");
      continue;
    }
    MPI_Bcast(key_buffer, sizeof(key_buffer), MPI_CHAR, MASTER_RANK, MPI_COMM_WORLD);
    triples.resize(n);
    static_assert(sizeof(Triple) == 3 * sizeof(int), "MPI triple layout");
    MPI_Bcast(triples.data(), 3 * n, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
    std::unique_ptr<binding_rows::Sink> sink;
    if (columns >= 0) {
      std::array<binding_rows::Size, 2> slice{{select.offset, select.limit}};
      MPI_Bcast(slice.data(), slice.size(), MPI_UNSIGNED_LONG_LONG, MASTER_RANK, MPI_COMM_WORLD);
      select.offset = slice[0];
      select.limit = slice[1];
      select.distinct = header[2];
      select.limited = header[3];
      select.emit = header[4];
      select.columns.resize(columns);
      MPI_Bcast(select.columns.data(), columns, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
      sink.reset(new binding_rows::Sink(select));
    }
    auto result = execute(data, index, threads, scratch.path(), key_buffer, triples,
                          sink && select.limited && select.limit == 0);
    if (sink && result.error.empty())
      running = binding_rows::publish(control, *sink, select, result.plan);
    else if (_my_rank == MASTER_RANK)
      running = control.reply(result.error.empty() ? "RESULT " + std::to_string(result.count) + result.plan
                                                  : result.error);
  }
  return 0;
}
}
