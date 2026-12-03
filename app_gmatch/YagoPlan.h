#pragma once

#include "GMatchSubgraph.h"
#include "util/query_stats.h"
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <vector>

namespace yago_match {
enum class Kind { Q1, Q2, Q3, Q4 };
struct Plan {
  Kind kind = Kind::Q1;
  int center = 0, other_center = 0;
  int link = 0, other_link = 0, birth = 0, name = 0, other_name = 0;
  bool incoming = false, late_names = false;
  bool reciprocal = false, pair_once = false;
};

inline bool accepts(const Plan &plan, edge_run::Mode mode) {
  switch (plan.kind) {
    case Kind::Q1: return mode == edge_run::YagoNamesFirst || mode == edge_run::YagoCityFirst;
    case Kind::Q2: return mode == edge_run::YagoFused;
    case Kind::Q4: return mode == edge_run::YagoFused || (plan.reciprocal && mode == edge_run::YagoReciprocal);
    case Kind::Q3: return mode == edge_run::YagoActor;
  }
  return false;
}

// Slots are query variables. Predicate roles bind to the input dictionary
// under a bijection. No data term or predicate number is built into a plan.
enum Role { Link, OtherLink, Birth, Name, OtherName, RoleCount };
struct Arc { int from; Role role; int to; };
struct Pattern { Kind kind; size_t vertices; std::vector<Arc> arcs; };
inline const std::vector<Pattern> &patterns() {
  static const std::vector<Pattern> all = {
    {Kind::Q1, 5, {{0,Link,1}, {0,Birth,2}, {1,Birth,2}, {0,Name,3}, {0,OtherName,4}}},
    {Kind::Q2, 6, {{0,Link,1}, {0,Birth,2}, {1,Birth,2}, {0,Name,3}, {0,OtherName,4},
                   {0,OtherLink,5}, {5,Birth,2}}},
    {Kind::Q3, 5, {{0,Link,1}, {3,Link,1}, {0,Name,2}, {3,Name,4}}},
    {Kind::Q4, 5, {{0,Link,1}, {0,Birth,2}, {1,Birth,2}, {0,Name,3}, {1,Name,4}}},
    {Kind::Q4, 5, {{0,Link,1}, {1,Link,0}, {0,Birth,2}, {1,Birth,2}, {0,Name,3}, {1,Name,4}}}
  };
  return all;
}

using ArcMap = std::map<std::pair<int, int>, int>;
inline bool match(const Pattern &pattern, const std::vector<int> &slots, const ArcMap &edges, Plan &plan) {
  std::array<int, RoleCount> predicates{};
  std::array<bool, RoleCount> bound{};
  std::set<int> used;
  for (const auto &arc : pattern.arcs) {
    auto it = edges.find({slots[arc.from], slots[arc.to]});
    if (it == edges.end()) return false;
    if (bound[arc.role]) {
      if (predicates[arc.role] != it->second) return false;
    } else {
      if (!used.insert(it->second).second) return false;
      predicates[arc.role] = it->second;
      bound[arc.role] = true;
    }
  }
  plan.kind = pattern.kind;
  plan.reciprocal = pattern.kind == Kind::Q4 && edges.count({slots[1], slots[0]});
  plan.center = slots[0];
  plan.other_center = slots[1]; // Object of the social link when running Q4 backwards.
  plan.link = predicates[Link];
  plan.other_link = predicates[OtherLink];
  plan.birth = predicates[Birth];
  plan.name = predicates[Name];
  plan.other_name = predicates[OtherName];
  return true;
}

inline bool identify(const std::vector<GMatchVertex *> &graph, Plan &plan) {
  if (graph.size() != 5 && graph.size() != 6) return false;
  std::vector<int> slots;
  ArcMap forward, reverse;
  for (auto *v : graph) {
    if (!v || v->id >= 0 || v->value.l != v->id) return false;
    slots.push_back(v->id);
    for (const auto &e : v->value.adj) {
      if (e.id >= 0 || e.id != e.l || e.id == v->id) return false;
      if (e.d == EdgeDirect::OUT) {
        if (!forward.emplace(std::make_pair(v->id, e.id), e.el).second) return false;
      } else if (e.d == EdgeDirect::IN) {
        if (!reverse.emplace(std::make_pair(e.id, v->id), e.el).second) return false;
      } else return false;
    }
  }
  std::sort(slots.begin(), slots.end());
  if (forward != reverse || std::adjacent_find(slots.begin(), slots.end()) != slots.end()) return false;
  for (const auto &pattern : patterns()) {
    if (slots.size() != pattern.vertices || forward.size() != pattern.arcs.size()) continue;
    do {
      if (match(pattern, slots, forward, plan)) return true;
    } while (std::next_permutation(slots.begin(), slots.end()));
  }
  return false;
}

inline bool compile(const std::vector<GMatchVertex *> &graph, Plan &plan) {
#ifdef PSPARQL_TRACE_BINDINGS
  return false; // Detailed bindings are produced by the general matcher.
#else
  return identify(graph, plan);
#endif
}
} // namespace yago_match
