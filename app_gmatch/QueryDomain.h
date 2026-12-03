#pragma once

#include "QueryExchange.h"
#include "QueryProfiles.h"
#include <algorithm>
#include <limits>
#include <unordered_map>

namespace query_domain {
using Table = hash_map<VertexID, GMatchVertex *>;

// Each posting contains owned RDF rows once, including when a subject has
// many objects with the same predicate. Pointers borrow the resident graph.
class PredicateIndex {
  using Postings = std::unordered_map<int, std::vector<GMatchVertex *>>;
  Postings outgoing, incoming;
  const std::vector<GMatchVertex *> empty;
public:
  void build(const std::vector<GMatchVertex *> &vertices) {
    for (auto *v : vertices)
      for (const auto &e : v->value.adj) {
        auto &rows = (e.d == EdgeDirect::OUT ? outgoing : incoming)[e.el];
        if (rows.empty() || rows.back() != v) rows.push_back(v);
      }
  }
  const std::vector<GMatchVertex *> &get(EdgeDirect direction, int predicate) const {
    const auto &postings = direction == EdgeDirect::OUT ? outgoing : incoming;
    const auto it = postings.find(predicate);
    return it == postings.end() ? empty : it->second;
  }
};

// Every vertex in these optimizations is a real RDF term with label == ID.
// In particular, the inverse adjacency at a fixed term is its exact posting.
inline const std::vector<GMatchVertex *> &candidates(const GMatchVertex &role, const Table &local,
                                                     const std::vector<GMatchVertex *> &vertices,
                                                     std::vector<GMatchVertex *> &posting) {
  posting.clear();
  if (role.id >= 0) {
    auto row = local.find(role.id);
    if (row != local.end()) posting.push_back(row->second);
    return posting;
  }
  std::vector<AdjItem> fixed;
  for (const auto &edge : role.value.adj)
    if (edge.l >= 0) fixed.push_back(edge);
  if (fixed.empty()) return vertices;

  // The directional degree is available without scanning each constant's list.
  // It bounds the cost of reading that list. Scan only the chosen constant.
  std::vector<unsigned long long> sizes(fixed.size(), 0);
  for (size_t i = 0; i < fixed.size(); ++i) {
    const auto found = local.find(fixed[i].id);
    if (found == local.end()) continue;
    const auto &data = found->second->value;
    sizes[i] = fixed[i].d == EdgeDirect::OUT ? data.inAdjSize : data.outAdjSize;
  }
  MPI_Allreduce(MPI_IN_PLACE, sizes.data(), sizes.size(), MPI_UNSIGNED_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
  const size_t best = std::min_element(sizes.begin(), sizes.end()) - sizes.begin();
  const auto &entry = fixed[best];
  if (_my_rank == MASTER_RANK && edge_run::stats)
    std::fprintf(stderr, "DOMAIN role=%d constant=%d predicate=%d directional_degree=%llu\n",
                 role.id, entry.id, entry.el, sizes[best]);
  if (sizes[best] == 0) return posting;
  // If an incident variable predicate is rarer across the entire graph than
  // the posting, the source owner can inspect its own row without sending a
  // large class list. Subsequent matching still checks every fixed condition.
  for (const auto &edge : role.value.adj) if (edge.l < 0) {
    const auto freq = query_profiles::query_predicates.find(edge.el);
    if (freq != query_profiles::query_predicates.end() && freq->second < sizes[best])
      return vertices;
  }
  edge_run::Packets outgoing(_num_workers);
  auto collect = [&](int id) {
    const auto found = local.find(id);
    if (found == local.end()) throw std::logic_error("candidate reached incorrect owner");
    posting.push_back(found->second);
  };
  auto constant = local.find(entry.id);
  if (constant != local.end()) {
    DefaultHash<VertexID> owner;
    const auto &adj = constant->second->value.adj;
    const auto direction = reverse_direction(entry.d);
    edge_run::add(edge_run::IndexItems, adj.size());
    // Dictionary IDs are nonnegative 32-bit integers. Send two per word.
    std::vector<int> pending(_num_workers, -1);
    for (const auto &edge : adj) {
      if (edge.d != direction || edge.el != entry.el) continue;
      const int rank = owner(edge.id);
      if (rank == _my_rank) {
        collect(edge.id);
      } else if (pending[rank] < 0) {
        pending[rank] = edge.id;
      } else {
        outgoing[rank].push_back(edge_run::pack_ids(pending[rank], edge.id));
        pending[rank] = -1;
      }
    }
    for (int rank = 0; rank < _num_workers; ++rank)
      if (pending[rank] >= 0) outgoing[rank].push_back(edge_run::pack_ids(pending[rank], -1));
  }
  for (const auto &packet : edge_run::exchange(outgoing, edge_run::RouteBytes))
    for (auto word : packet) {
      const auto pair = edge_run::unpack_ids(word);
      collect(pair.first);
      if (pair.second >= 0) collect(pair.second);
    }
  return posting;
}
} // namespace query_domain
