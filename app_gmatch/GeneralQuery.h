#pragma once

#include "comm-struct.h"
#include <algorithm>
#include <limits>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace general_query {
// A data triple can participate in a BGP only if it matches at least one
// of its patterns. Two different variables may bind the same data term.
class InputFilter {
  struct Pattern { Label subject, object; bool self; };
  struct Alternatives { bool any = false; std::vector<Pattern> patterns; };
  std::unordered_map<EdgeLabel, Alternatives> predicates;

public:
  bool compile(const std::vector<GMatchVertex *> &query) {
    predicates.clear();
    if (query.empty()) return false;
    std::unordered_map<int, const GMatchVertex *> roles;
    for (const auto *v : query) {
      if (!v || v->value.adj.empty() || !roles.emplace(v->id, v).second) return false;
    }
    std::vector<int> pending{query.front()->id};
    std::unordered_set<int> seen{pending.front()};
    while (!pending.empty()) {
      const auto *v = roles.at(pending.back());
      pending.pop_back();
      for (const auto &e : v->value.adj) {
        if (!roles.count(e.id)) return false;
        if (seen.insert(e.id).second) pending.push_back(e.id);
        if (e.d != EdgeDirect::OUT) continue;
        auto &alternatives = predicates[e.el];
        const bool self = v->id == e.id;
        if (v->value.l < 0 && e.l < 0 && !self) {
          alternatives.any = true;
          alternatives.patterns.clear();
        } else if (!alternatives.any) {
          alternatives.patterns.push_back({v->value.l, e.l, self});
        }
      }
    }
    return seen.size() == query.size() && !predicates.empty();
  }

  bool accepts(Label subject, const AdjItem &edge, bool self) const {
    auto it = predicates.find(edge.el);
    if (it == predicates.end()) return false;
    if (it->second.any) return true;
    for (const auto &p : it->second.patterns)
      if ((p.subject < 0 || p.subject == subject) && (p.object < 0 || p.object == edge.l) &&
          (!p.self || self)) return true;
    return false;
  }
};

// Keep BFS dependencies and the chosen initial pair. Within a level, visit
// roles with more already-bound constraints and a rarer incoming match first.
inline void order_levels(QueryVertexVec &levels, int second, const std::map<int, unsigned long long> &frequency) {
  std::unordered_set<int> bound;
  for (auto &level : levels) {
    if (level.size() > 1) {
      using Priority = std::tuple<bool, int, bool, unsigned long long, int>;
      std::unordered_map<int, Priority> keys;
      for (const auto &v : level) {
        int links = 0;
        auto rarest = std::numeric_limits<unsigned long long>::max();
        for (const auto &e : v.value.adj) {
          if (!bound.count(e.id)) continue;
          ++links;
          rarest = std::min(rarest, frequency.at(e.el));
        }
        keys.emplace(v.id, Priority{v.id != second, -links, v.value.l < 0, rarest, v.id});
      }
      std::sort(level.begin(), level.end(), [&](const QueryVertex &a, const QueryVertex &b) {
        return keys.at(a.id) < keys.at(b.id);
      });
    }
    for (const auto &v : level) bound.insert(v.id);
  }
}
} // namespace general_query
