#ifndef PSPARQL_QUERY_STATS_H
#define PSPARQL_QUERY_STATS_H

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mpi.h>

namespace edge_run {
enum Mode { Root, Solo, Endpoint, Random, Plain, Full, Residual, Reuse, Balanced, Auto,
            LocalStar, Pivot, PackedStar, ReducedPivot, YagoNamesFirst, YagoCityFirst,
            YagoFused, YagoActor, YagoReciprocal, ModeCount };
static const char *const mode_names[] = {"root", "edge",     "endpoint", "random", "plain",
                                         "full", "residual", "reuse",    "balanced", "auto",
                                         "star", "pivot", "packed-star", "reduced-pivot",
                                         "yago-names-first", "yago-city-first", "yago-fused", "yago-actor",
                                         "yago-reciprocal"};
static_assert(sizeof(mode_names) / sizeof(*mode_names) == ModeCount, "missing query mode name");
inline bool is_pivot(Mode m) { return m == Pivot || m == ReducedPivot; }
inline bool is_yago(Mode m) { return m >= YagoNamesFirst && m <= YagoReciprocal; }
inline bool is_direct(Mode m) { return m == LocalStar || m == PackedStar || is_pivot(m) || is_yago(m); }
static Mode mode = Auto;
static bool auto_root = false;
static bool selected_empty = false;
static std::atomic<bool> count_overflow(false);

// Counts are nonnegative. An overflowing partial sum is also an overflow
// of the final query result and can be reported after the ranks synchronize.
inline void add_count(size_t &value, size_t term) {
  if (term > std::numeric_limits<size_t>::max() - value)
    count_overflow.store(true, std::memory_order_relaxed);
  else value += term;
}
static int batch = 4096;
static bool stats = false;
static bool footprints = false;
static bool global_footprint = true;
static unsigned long long rank_max_task_triples = 0;
static unsigned long long rank_max_preparation_triples = 0;
#ifdef PSPARQL_MATCHED_SHUFFLE
static bool shuffle_groups = true;
#else
static bool shuffle_groups = false;
#endif
enum Metric {
  Seeds,
  Groups,
  JoinedGroups,
  ScanItems,
  ListBuilds,
  Intersections,
  SummaryItems,
  SummaryBytes,
  RouteBytes,
  ResponseBytes,
  MemoHits,
  VertexCopies,
  TripleCopies,
  UniqueVertices,
  UniqueTriples,
  IndexItems,
  ProbeItems,
  CandidateRows,
  PreparationRows,
  PreparationTriples,
  Metrics
};
static const char *const names[] = {
    "seeds",         "groups",        "multi_seed_groups", "scan_items",      "list_builds",
    "intersections", "summary_items", "summary_bytes",     "route_bytes",     "response_bytes",
    "memo_hits",     "vertex_copies", "triple_copies",     "unique_vertices", "unique_triples",
    "index_items",   "probe_items",   "candidate_rows", "preparation_rows", "preparation_triples"};
static std::atomic<unsigned long long> totals[Metrics]{};
static thread_local unsigned long long local[Metrics]{};
inline void add(Metric m, size_t n = 1) {
  if (stats)
    local[m] += n;
}
inline void flush() {
  if (!stats)
    return;
  for (int i = 0; i < Metrics; ++i)
    if (local[i]) {
      totals[i].fetch_add(local[i], std::memory_order_relaxed);
      local[i] = 0;
    }
}
inline void report(int rank) {
  if (!stats)
    return;
  flush();
  unsigned long long src[Metrics], sum[Metrics];
  for (int i = 0; i < Metrics; ++i)
    src[i] = totals[i].load();
  MPI_Reduce(src, sum, Metrics, MPI_UNSIGNED_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
  unsigned long long peaks[] = {rank_max_task_triples, rank_max_preparation_triples};
  unsigned long long global_peaks[2] = {};
  if (footprints)
    MPI_Reduce(peaks, global_peaks, 2, MPI_UNSIGNED_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
  if (rank == 0) {
    printf("PSPARQL_METRICS mode=%s selected=%s", auto_root ? "auto" : mode_names[mode],
           selected_empty ? "empty" : (mode == Auto ? "reuse" : mode_names[mode]));
    for (int i = 0; i < Metrics; ++i)
      printf(" %s=%llu", names[i], sum[i]);
    if (footprints)
      printf(" max_task_triples=%llu max_preparation_triples=%llu global_footprint=%d task_rdf_footprint_collected=%d",
             global_peaks[0], global_peaks[1], global_footprint, mode != YagoActor);
    puts("");
  }
}
} // namespace edge_run
#endif
