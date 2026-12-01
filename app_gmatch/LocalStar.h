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
    if (v->id < 0 && v->value.adj.size() == query.size() - 1) {
      if (center) return false;
      center = v;
    }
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
  if (star.fixed.empty()) return false;
  plan = std::move(star);
  return true;
}

using Lists = std::vector<std::vector<int>>;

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

inline unsigned long long count_row(const Plan &plan, const GMatchVertex &center, Lists &lists,
                                    edge_run::Footprint *footprint) {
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

  if (!lists.empty()) {
    for (auto &ids : lists) ids.clear();
    edge_run::add(edge_run::ListBuilds, lists.size());
    edge_run::add(edge_run::ScanItems, adj.size());
    for (const auto &e : adj) {
      for (size_t i = 0; i < lists.size(); ++i) {
        const auto &leaf = plan.leaves[i];
        if (e.d != leaf.d || e.el != leaf.el) continue;
        auto &ids = lists[i];
        if (!ids.empty() && ids.back() == e.id) continue;
        ids.push_back(e.id);
        if (footprint) footprint->fact(center.id, e.d, e.el, e.id);
      }
    }
    for (const auto &ids : lists)
      if (ids.empty()) return 0;
  }

  // Each variable leaf has just one incident edge. Its witnesses may coincide
  // with those of any other leaf or with the center itself.
  unsigned long long count = 1;
  for (const auto &ids : lists) {
    if (ids.size() > 1 && count > std::numeric_limits<unsigned long long>::max() / ids.size())
      throw std::overflow_error("star result count exceeds unsigned long long");
    count *= ids.size();
  }
#ifdef PSPARQL_TRACE_BINDINGS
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
  Lists lists(plan.leaves.size());
  for (size_t begin = 0; begin < centers.size();) {
    const size_t size = std::min(cap, centers.size() - begin);
    const size_t end = begin + size;
    edge_run::add(edge_run::CandidateRows, size);
    edge_run::add(edge_run::Seeds, size);
    edge_run::add(edge_run::Groups);
    edge_run::add(edge_run::JoinedGroups, size > 1);
    edge_run::Footprint retained;
    for (size_t i = begin; i < end; ++i) {
      auto count = count_row(plan, *centers[i], lists, edge_run::footprints ? &retained : nullptr);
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
