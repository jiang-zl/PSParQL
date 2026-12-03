#pragma once

#include "QueryExchange.h"
#include "YagoPlan.h"
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace yago_match {
// Input files may split the two directions of a marriage, either birthplace
// and either name across different ranks. Reduce complete relations before
// dropping any facts. The large input file is read just once.
class Q4Input {
  using Word = edge_run::Word;
  struct Edge { int subject, subject_label, object, object_label; };
  std::deque<Edge> links, births, names;
  // At most 1 MiB of packed keys per replicated relation. Above the limit
  // the ordinary distributed matcher checks the remaining conditions.
  static constexpr int key_limit = (1 << 20) / sizeof(Word);

  static Word pair_key(int a, int b) {
    return edge_run::pack_ids(std::min(a, b), std::max(a, b));
  }

  static bool gather_keys(const std::deque<Edge> &edges, const std::unordered_set<int> *people,
                          std::vector<Word> &all) {
    std::vector<Word> local;
    for (const auto &edge : edges) {
      if (people && !people->count(edge.subject)) continue;
      local.push_back(edge_run::pack_ids(edge.subject, edge.object));
      if (local.size() > key_limit) break;
    }
    int n = static_cast<int>(local.size());
    std::vector<int> sizes(_num_workers), offsets(_num_workers);
    MPI_Allgather(&n, 1, MPI_INT, sizes.data(), 1, MPI_INT, MPI_COMM_WORLD);
    int total = 0;
    for (int r = 0; r < _num_workers; ++r) {
      if (sizes[r] > key_limit - total) return false;
      offsets[r] = total;
      total += sizes[r];
    }
    all.resize(total);
    if (total)
      MPI_Allgatherv(local.data(), n, MPI_UNSIGNED_LONG_LONG, all.data(), sizes.data(), offsets.data(),
                     MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    return true;
  }

  using Cities = std::unordered_map<int, std::unordered_set<int>>;
  static bool same_city(Word pair, const Cities &cities) {
    const auto ends = edge_run::unpack_ids(pair);
    auto a = cities.find(ends.first), b = cities.find(ends.second);
    if (a == cities.end() || b == cities.end()) return false;
    if (a->second.size() > b->second.size()) std::swap(a, b);
    for (int city : a->second) if (b->second.count(city)) return true;
    return false;
  }

public:
  enum Stage { Predicates, Mutual, SameCity };
  Stage stage = Predicates;

  void add(const Plan &plan, int id, Label label, const AdjItem &edge) {
    auto &rows = edge.el == plan.link ? links : (edge.el == plan.birth ? births : names);
    rows.push_back({id, label, edge.id, edge.l});
  }

  template <class Emit> void finish(const Plan &plan, Emit emit) {
    std::unordered_set<Word> pairs;
    std::unordered_set<int> people;
    std::vector<Word> keys;
    if (gather_keys(links, nullptr, keys)) {
      stage = Mutual;
      for (Word key : keys) {
        const auto ends = edge_run::unpack_ids(key);
        if (ends.first > ends.second ||
            !std::binary_search(keys.begin(), keys.end(), edge_run::pack_ids(ends.second, ends.first))) continue;
        pairs.insert(key);
        people.insert(ends.first);
        people.insert(ends.second);
      }
      if (!pairs.empty() && gather_keys(births, &people, keys)) {
        stage = SameCity;
        Cities cities;
        for (Word key : keys) {
          const auto birth = edge_run::unpack_ids(key);
          cities[birth.first].insert(birth.second);
        }
        people.clear();
        for (auto it = pairs.begin(); it != pairs.end();) {
          if (!same_city(*it, cities)) { it = pairs.erase(it); continue; }
          const auto ends = edge_run::unpack_ids(*it++);
          people.insert(ends.first);
          people.insert(ends.second);
        }
      }
    }
    auto drain = [&](std::deque<Edge> &rows, int predicate) {
      while (!rows.empty()) {
        const auto edge = rows.front();
        rows.pop_front();
        if (stage != Predicates && (predicate == plan.link
            ? !pairs.count(pair_key(edge.subject, edge.object)) : !people.count(edge.subject))) continue;
        emit(edge.subject, edge.subject_label, AdjItem{edge.object, edge.object_label, EdgeDirect::OUT, predicate});
      }
    };
    drain(names, plan.name);
    drain(births, plan.birth);
    drain(links, plan.link);
  }

  const char *stage_name() const {
    return stage == SameCity ? "same-city" : (stage == Mutual ? "mutual" : "predicates");
  }
};
} // namespace yago_match
