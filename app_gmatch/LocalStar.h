#pragma once

#include "GraphCensus.h"
#include <algorithm>
#include <cstdio>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace local_star {
struct Plan {
  int center = 0;
  std::vector<AdjItem> fixed, leaves;
};

inline bool compile(const std::vector<GMatchVertex *> &query, Plan &plan) {
  if (query.size() < 2) return false;
  std::map<int, const GMatchVertex *> roles;
  const GMatchVertex *center = nullptr;
  for (const auto *v : query) {
    // The RDF converter uses the dictionary ID as both role ID and label.
    if (!v || v->id != v->value.l || !roles.emplace(v->id, v).second) return false;
    if (v->value.adj.size() != query.size() - 1) continue;
    // A single triple can be read from either end. Prefer an exact term
    // lookup, then its subject. Larger stars have one possible center.
    if (!center || (v->id >= 0 && center->id < 0) ||
        ((v->id >= 0) == (center->id >= 0) && v->value.adj.front().d == EdgeDirect::OUT))
      center = v;
  }
  if (!center) return false;

  Plan star;
  star.center = center->id;
  for (const auto &edge : center->value.adj) {
    auto leaf = roles.find(edge.id);
    if (leaf == roles.end() || edge.id == center->id || edge.l != leaf->second->value.l ||
        (edge.d != EdgeDirect::IN && edge.d != EdgeDirect::OUT)) return false;
    const auto &back = leaf->second->value.adj;
    AdjItem expected{center->id, center->value.l, reverse_direction(edge.d), edge.el};
    if (back.size() != 1 || !(back.front() == expected)) return false;
    (edge.id < 0 ? star.leaves : star.fixed).push_back(edge);
    roles.erase(leaf);
  }
  plan = std::move(star);
  return true;
}

using Lists = std::vector<std::vector<int>>;

struct LeafCounts {
  std::map<std::pair<EdgeDirect, int>, size_t> channels;
  std::vector<size_t> leaf_channels;
  std::vector<unsigned long long> sizes;
#ifdef PSPARQL_TRACE_BINDINGS
  Lists witnesses;
#endif
  explicit LeafCounts(const std::vector<AdjItem> &leaves) {
    for (const auto &leaf : leaves) {
      auto slot = channels.emplace(std::make_pair(leaf.d, leaf.el), channels.size());
      leaf_channels.push_back(slot.first->second);
    }
    sizes.resize(channels.size());
#ifdef PSPARQL_TRACE_BINDINGS
    witnesses.resize(channels.size());
#endif
  }
};

#ifdef PSPARQL_TRACE_BINDINGS
inline void trace(const Plan &plan, int center, const Lists &lists,
                  std::vector<int> &binding, size_t depth) {
  if (depth < lists.size()) {
    for (int id : lists[depth]) {
      binding[depth] = id;
      trace(plan, center, lists, binding, depth + 1);
    }
    return;
  }
  std::ostringstream row;
  row << "BIND " << plan.center << '=' << center;
  for (const auto &e : plan.fixed) row << ' ' << e.id << '=' << e.id;
  for (size_t i = 0; i < lists.size(); ++i) row << ' ' << plan.leaves[i].id << '=' << binding[i];
  row << '\n';
  std::fputs(row.str().c_str(), stdout);
}
#endif

inline unsigned long long count_row(const Plan &plan, const GMatchVertex &center, LeafCounts &counts,
                                    edge_run::Footprint *footprint) {
  if (plan.center >= 0 && center.id != plan.center) return 0;
  const auto &adj = center.value.adj;
  if (footprint) footprint->vertices.insert(center.id);
  for (const auto &fixed : plan.fixed) {
    // Loaded adjacency is sorted by neighbor ID, direction, predicate and label.
    auto pos = std::lower_bound(adj.begin(), adj.end(), fixed, [](const AdjItem &a, const AdjItem &b) {
      edge_run::add(edge_run::ProbeItems);
      return edge_less(a, b);
    });
    if (pos == adj.end()) return 0;
    edge_run::add(edge_run::ProbeItems);
    if (!(*pos == fixed)) return 0;
    if (footprint) footprint->fact(center.id, fixed.d, fixed.el, fixed.id);
  }

  if (!counts.sizes.empty()) {
    std::fill(counts.sizes.begin(), counts.sizes.end(), 0);
#ifdef PSPARQL_TRACE_BINDINGS
    for (auto &ids : counts.witnesses) ids.clear();
#endif
    edge_run::add(edge_run::ListBuilds, counts.sizes.size());
    edge_run::add(edge_run::ScanItems, adj.size());
    for (const auto &e : adj) {
      auto channel = counts.channels.find({e.d, e.el});
      if (channel == counts.channels.end()) continue;
      // Finalized RDF rows contain one entry per distinct triple.
      ++counts.sizes[channel->second];
#ifdef PSPARQL_TRACE_BINDINGS
      counts.witnesses[channel->second].push_back(e.id);
#endif
      if (footprint) footprint->fact(center.id, e.d, e.el, e.id);
    }
    if (std::find(counts.sizes.begin(), counts.sizes.end(), 0) != counts.sizes.end()) return 0;
  }

  // Each variable leaf has just one incident edge. Its witnesses may coincide
  // with those of any other leaf or with the center itself.
  unsigned long long count = 1;
  for (size_t slot : counts.leaf_channels) {
    const auto n = counts.sizes[slot];
    if (n > 1 && count > std::numeric_limits<unsigned long long>::max() / n)
      throw std::overflow_error("star result count exceeds unsigned long long");
    count *= n;
  }
#ifdef PSPARQL_TRACE_BINDINGS
  Lists lists;
  for (size_t slot : counts.leaf_channels) lists.push_back(counts.witnesses[slot]);
  std::vector<int> binding(lists.size());
  trace(plan, center.id, lists, binding, 0);
#endif
  return count;
}

inline bool ordered_centers(const std::vector<GMatchVertex *> &rows) {
  const GMatchVertex *previous = nullptr;
  for (const auto *row : rows) {
    if (!row || (previous && previous->id >= row->id)) return false;
    previous = row;
  }
  return true;
}

inline unsigned long long evaluate(const Plan &plan, const std::vector<GMatchVertex *> &candidates,
                                   size_t cap, bool unique_input = false) {
  if (!cap) throw std::invalid_argument("star group capacity must be positive");
  // The worker supplies one non-null row per owned ID, in any order.
  // General callers retain the first occurrence of each center.
  std::vector<GMatchVertex *> unique;
  const bool deduplicate = !unique_input && !ordered_centers(candidates);
  if (deduplicate) {
    std::unordered_set<int> assigned;
    assigned.reserve(candidates.size());
    unique.reserve(candidates.size());
    for (auto *v : candidates)
      if (v && assigned.insert(v->id).second) unique.push_back(v);
  }
  const auto &centers = deduplicate ? unique : candidates;
  unsigned long long total = 0;
  LeafCounts counts(plan.leaves);
  for (size_t begin = 0; begin < centers.size();) {
    const size_t size = std::min(cap, centers.size() - begin);
    const size_t end = begin + size;
    edge_run::add(edge_run::CandidateRows, size);
    edge_run::add(edge_run::Seeds, size);
    edge_run::add(edge_run::Groups);
    edge_run::add(edge_run::JoinedGroups, size > 1);
    edge_run::Footprint retained;
    for (size_t i = begin; i < end; ++i) {
      auto count = count_row(plan, *centers[i], counts, edge_run::footprints ? &retained : nullptr);
      if (count > std::numeric_limits<unsigned long long>::max() - total)
        throw std::overflow_error("star result count exceeds unsigned long long");
      total += count;
    }
    if (edge_run::footprints) edge_run::accumulate(retained);
    begin = end;
  }
  edge_run::flush();
  return total;
}
} // namespace local_star
