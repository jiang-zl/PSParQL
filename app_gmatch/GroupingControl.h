#pragma once

#include "util/query_stats.h"
#include <array>

namespace edge_run {
// A control changes only the grouping of a single query's qualified data edges.
// The query profile still chooses its starting edge and complete matching order.
static int control_mode = -1;
static int control_batch = 0;

inline bool read_grouping_control(bool use_profile) {
  std::array<int, 4> options{{-1, 0, 0, 1}};
  if (_my_rank == 0) {
    const char *name = std::getenv("PSPARQL_ABLATION");
    const char *capacity = std::getenv("PSPARQL_ABLATION_BATCH");
    if (name && *name) {
      const std::pair<const char *, Mode> modes[] = {
          {"single", Solo}, {"hash", Random}, {"balanced", Balanced}, {"full", Full}, {"reuse", Reuse},
          {"shuffle-full", Full}, {"shuffle-reuse", Reuse}};
      for (const auto &entry : modes)
        if (!std::strcmp(name, entry.first)) options[0] = entry.second;
      options[2] = !std::strcmp(name, "shuffle-full") || !std::strcmp(name, "shuffle-reuse");
      options[3] = use_profile && options[0] >= 0;
    }
    if (capacity && *capacity) {
      char *end = nullptr;
      long n = std::strtol(capacity, &end, 10);
      if (options[0] < 0 || *end || n < 1 || n > 4096) options[3] = 0;
      else options[1] = static_cast<int>(n);
    }
    if (!options[3])
      std::fprintf(stderr, "Use DATA QUERY THREADS with PSPARQL_ABLATION=single|hash|balanced|full|reuse|shuffle-full|shuffle-reuse and optional PSPARQL_ABLATION_BATCH=1..4096\n");
  }
  MPI_Bcast(options.data(), options.size(), MPI_INT, 0, MPI_COMM_WORLD);
  control_mode = options[0];
  control_batch = options[1];
  if (control_mode >= 0) shuffle_groups = options[2];
  return options[3];
}

inline void apply_grouping_control(bool single_query) {
  if (control_mode < 0) return;
  if (!single_query) {
    if (_my_rank == 0) std::fprintf(stderr, "Grouping controls compare one query at a time\n");
    MPI_Abort(MPI_COMM_WORLD, 2);
  }
  mode = static_cast<Mode>(control_mode);
  if (control_batch) batch = control_batch;
}
} // namespace edge_run
