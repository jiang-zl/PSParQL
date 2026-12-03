#pragma once

#include "GraphCensus.h"
#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pivot_match {
using Slice = std::pair<EdgeDirect, int>;
using Lists = std::vector<std::vector<int>>;
using Word = edge_run::Word;
using Table = hash_map<VertexID, GMatchVertex *>;
using Query = std::map<int, const GMatchVertex *>;

struct Schema {
  std::vector<AdjItem> fixed;
  std::vector<Slice> slices;
  std::vector<int> reciprocal_predicates;
  size_t min_in = 0, min_out = 0;
  size_t fixed_outside_slices = 0;

  int slot(const AdjItem &e) const {
    return std::lower_bound(slices.begin(), slices.end(), Slice(e.d, e.el)) - slices.begin();
  }
  void finish() {
    min_in = min_out = fixed_outside_slices = 0;
    reciprocal_predicates.clear();
    std::sort(fixed.begin(), fixed.end(), edge_less);
    std::sort(slices.begin(), slices.end());
    slices.erase(std::unique(slices.begin(), slices.end()), slices.end());
    for (const auto &e : fixed)
      if (!std::binary_search(slices.begin(), slices.end(), Slice(e.d, e.el))) ++fixed_outside_slices;
    // Different variables can bind the same neighbor, but distinct channels
    // always require distinct adjacency entries. Fixed neighbors may also
    // witness a variable occurrence on the same channel.
    std::set<Slice> channels(slices.begin(), slices.end());
    for (const auto &e : fixed) channels.emplace(e.d, e.el);
    for (const auto &c : channels) {
      (c.first == EdgeDirect::IN ? min_in : min_out)++;
      if (c.first == EdgeDirect::IN && channels.count({EdgeDirect::OUT, c.second}))
        reciprocal_predicates.push_back(c.second);
    }
  }
};
struct Link { int other, slot; bool outgoing; };
struct Core {
  int id, at_pivot, schema;
  std::vector<int> leaves;
  std::vector<Link> links;
};
struct Component {
  std::vector<int> order;
  size_t copies;
};
struct Plan {
  int center = 0;
  Schema pivot;
  std::vector<int> leaves;
  std::vector<Core> cores;
  std::vector<Schema> schemas;
  std::vector<std::pair<int, int>> requests; // (pivot slice, spoke schema)
  std::vector<Component> components;
};

inline bool eligible(const GMatchVertex &pivot, const Query &query) {
  std::set<int> neighbors;
  for (const auto &e : pivot.value.adj) if (e.id < 0) neighbors.insert(e.id);
  for (const auto &item : query) {
    if (item.first >= 0 || item.first == pivot.id || neighbors.count(item.first)) continue;
    const auto &adj = item.second->value.adj;
    if (adj.size() != 1 || !neighbors.count(adj.front().id)) return false;
  }
  return true;
}

inline void compile_components(Plan &p) {
  // Select a connected order within each component. Starting at a subject
  // enables subsequent roles to enumerate its outgoing projection directly.
  std::vector<bool> used(p.cores.size());
  size_t remaining = used.size();
  while (remaining) {
    Component part{{}, 1};
    std::set<int> here;
    while (true) {
      int best = -1;
      std::tuple<int, int, int> score(-1, -1, -1);
      for (size_t i = 0; i < used.size(); ++i) {
        if (used[i]) continue;
        int bound = 0, guided = 0, outgoing = 0;
        for (const auto &link : p.cores[i].links) {
          if (here.count(link.other)) { ++bound; guided += !link.outgoing; }
          else outgoing += link.outgoing;
        }
        if (!here.empty() && !bound) continue;
        auto rank = std::make_tuple(guided, bound, outgoing);
        if (best < 0 || rank > score) { best = i; score = rank; }
      }
      if (best < 0) break;
      used[best] = true;
      --remaining;
      part.order.push_back(best);
      here.insert(best);
    }
    // Symmetric independent spokes have the same sum over a pivot's slice.
    // Keep their multiplicity so that, e.g., two actors can be the same actor.
    bool shared = false;
    if (part.order.size() == 1) {
      const auto &a = p.cores[part.order.front()];
      for (auto &other : p.components) {
        if (other.order.size() != 1) continue;
        const auto &b = p.cores[other.order.front()];
        if (a.at_pivot == b.at_pivot && a.schema == b.schema && a.leaves == b.leaves) {
          ++other.copies;
          shared = true;
          break;
        }
      }
    }
    if (!shared) p.components.push_back(std::move(part));
  }
}

inline bool compile(const std::vector<GMatchVertex *> &graph, int preferred_center, Plan &plan,
                    const std::set<int> &allowed_centers = {}) {
#ifdef PSPARQL_TRACE_BINDINGS
  // The full-binding matcher handles traces. This operator factorizes counts.
  return false;
#endif
  if (graph.size() < 2) return false;
  Query q;
  for (const auto *v : graph)
    if (!v || v->id != v->value.l || v->value.adj.empty() || !q.emplace(v->id, v).second)
      return false;
  for (const auto &item : q) {
    std::set<int> distinct;
    for (const auto &e : item.second->value.adj) {
      auto other = q.find(e.id);
      if (e.id == item.first || e.id != e.l || other == q.end() || !distinct.insert(e.id).second ||
          (e.d != EdgeDirect::IN && e.d != EdgeDirect::OUT) || (e.id >= 0 && item.first >= 0))
        return false;
      AdjItem back{item.first, item.first, reverse_direction(e.d), e.el};
      const auto &adj = other->second->value.adj;
      if (std::find(adj.begin(), adj.end(), back) == adj.end()) return false;
    }
  }
  const GMatchVertex *pivot = nullptr;
  for (const auto &item : q) {
    const auto *v = item.second;
    if (v->id >= 0 || (!allowed_centers.empty() && !allowed_centers.count(v->id)) || !eligible(*v, q))
      continue;
    if (v->id == preferred_center) { pivot = v; break; }
    if (!pivot || v->value.adj.size() > pivot->value.adj.size()) pivot = v;
  }
  if (!pivot) return false;

  Plan p;
  p.center = pivot->id;
  for (const auto &e : pivot->value.adj) {
    if (e.id >= 0) p.pivot.fixed.push_back(e);
    else p.pivot.slices.emplace_back(e.d, e.el);
  }
  p.pivot.finish();
  std::map<int, int> index;
  std::set<std::pair<int, int>> requests;
  for (const auto &e : pivot->value.adj) {
    if (e.id >= 0) continue;
    const auto &adj = q.at(e.id)->value.adj;
    int slot = p.pivot.slot(e);
    if (adj.size() == 1) { p.leaves.push_back(slot); continue; }
    Schema row;
    for (const auto &a : adj) {
      if (a.id >= 0) row.fixed.push_back(a);
      else if (a.id != p.center && (q.at(a.id)->value.adj.size() == 1 || a.d == EdgeDirect::OUT))
        row.slices.emplace_back(a.d, a.el);
    }
    row.finish();
    Core core{e.id, slot, -1, {}, {}};
    for (const auto &a : adj)
      if (a.id < 0 && a.id != p.center && q.at(a.id)->value.adj.size() == 1)
        core.leaves.push_back(row.slot(a));
    std::sort(core.leaves.begin(), core.leaves.end());
    if (!row.fixed.empty() || !row.slices.empty()) {
      size_t s = 0;
      while (s < p.schemas.size() && (p.schemas[s].fixed != row.fixed || p.schemas[s].slices != row.slices)) ++s;
      if (s == p.schemas.size()) p.schemas.push_back(std::move(row));
      core.schema = s;
      requests.emplace(slot, core.schema);
    }
    index.emplace(core.id, p.cores.size());
    p.cores.push_back(std::move(core));
  }
  p.requests.assign(requests.begin(), requests.end());
  for (size_t i = 0; i < p.cores.size(); ++i) {
    auto &core = p.cores[i];
    for (const auto &e : q.at(core.id)->value.adj) {
      auto other = index.find(e.id);
      if (other == index.end() || e.d != EdgeDirect::OUT) continue;
      int slot = p.schemas[core.schema].slot(e);
      core.links.push_back({other->second, slot, true});
      p.cores[other->second].links.push_back({static_cast<int>(i), slot, false});
    }
  }
  compile_components(p);
  plan = std::move(p);
  return true;
}

using IdList = std::vector<int>;
using SharedList = std::shared_ptr<const IdList>;
struct Projection {
  bool valid = false;
  Lists lists;
  std::vector<SharedList> shared;
  const IdList &at(size_t slot) const {
    return !shared.empty() && shared[slot] ? *shared[slot] : lists[slot];
  }
  void retain(size_t slot, SharedList payload) {
    if (shared.empty()) shared.resize(lists.size());
    shared[slot] = std::move(payload);
  }
};
inline bool project(const GMatchVertex &v, const Schema &schema, Lists &lists) {
  edge_run::add(edge_run::CandidateRows);
  if (static_cast<size_t>(v.value.inAdjSize) < schema.min_in ||
      static_cast<size_t>(v.value.outAdjSize) < schema.min_out) return false;
  const auto &adj = v.value.adj;
  for (const auto &fixed : schema.fixed) {
    auto pos = std::lower_bound(adj.begin(), adj.end(), fixed, [](const AdjItem &a, const AdjItem &b) {
      edge_run::add(edge_run::ProbeItems);
      return edge_less(a, b);
    });
    if (pos == adj.end()) return false;
    edge_run::add(edge_run::ProbeItems);
    if (!(*pos == fixed)) return false;
  }
  if (schema.slices.empty()) return true;
  lists.resize(schema.slices.size());
  for (auto &ids : lists) ids.clear();
  edge_run::add(edge_run::ListBuilds, lists.size());
  edge_run::add(edge_run::ScanItems, adj.size());
  for (const auto &e : adj) {
    for (size_t j = 0; j < schema.slices.size(); ++j) {
      const auto &slice = schema.slices[j];
      if (slice.first != e.d || slice.second != e.el) continue;
      auto &ids = lists[j];
      if (ids.empty() || ids.back() != e.id) ids.push_back(e.id);
      break;
    }
  }
  for (const auto &ids : lists) if (ids.empty()) return false;
  return true;
}

struct Center { int id; Lists lists; };
using Cache = std::unordered_map<Word, Projection>;
inline void project_owned(Word key, const Plan &p, const Table &table, Projection &out) {
  auto parts = edge_run::unpack_ids(key);
  auto pos = table.find(parts.second);
  if (pos != table.end()) out.valid = project(*pos->second, p.schemas[parts.first], out.lists);
  if (!out.valid) out.lists.clear();
}
// A zero header rejects a spoke. Successful nonempty slices carry their length
// and two 32-bit dictionary IDs per word. A fixed-only row uses one status word.
inline void encode_ids(const std::vector<int> &ids, std::vector<Word> &out) {
  out.push_back(ids.size());
  for (size_t i = 0; i < ids.size(); i += 2)
    out.push_back(edge_run::pack_ids(ids[i], i + 1 < ids.size() ? ids[i + 1] : 0));
}
inline void decode_ids(std::vector<int> &ids, const std::vector<Word> &in, size_t &i) {
  const size_t n = in.at(i++);
  ids.clear();
  ids.reserve(n);
  for (size_t j = 0; j < n; j += 2) {
    auto pair = edge_run::unpack_ids(in.at(i++));
    ids.push_back(pair.first);
    if (j + 1 < n) ids.push_back(pair.second);
  }
}
inline void encode(const Projection &row, std::vector<Word> &out) {
  if (!row.valid || row.lists.empty()) { out.push_back(row.valid); return; }
  for (size_t i = 0; i < row.lists.size(); ++i) encode_ids(row.at(i), out);
}
inline void decode(Projection &row, size_t width, const std::vector<Word> &in, size_t &i) {
  row.shared.clear();
  row.valid = in.at(i) != 0;
  if (!row.valid || !width) { ++i; row.lists.clear(); return; }
  row.lists.resize(width);
  for (auto &ids : row.lists) decode_ids(ids, in, i);
}

inline Cache fetch(const Plan &p, const std::vector<Center> &centers, const Table &table) {
  Cache rows;
  if (p.requests.empty()) return rows;
  edge_run::Packets requests(_num_workers);
  DefaultHash<VertexID> owner;
  for (const auto &center : centers) {
    for (const auto &need : p.requests) {
      for (int id : center.lists[need.first]) {
        Word key = edge_run::pack_ids(need.second, id);
        auto inserted = rows.emplace(key, Projection{});
        if (!inserted.second) continue;
        int rank = owner(id);
        if (rank == _my_rank) project_owned(key, p, table, inserted.first->second);
        else requests[rank].push_back(key);
      }
    }
  }
  if (_num_workers == 1) return rows;
  auto asked = edge_run::exchange(requests, edge_run::RouteBytes);
  edge_run::Packets replies(_num_workers);
  for (int rank = 0; rank < _num_workers; ++rank) {
    for (Word key : asked[rank]) {
      // The same owner may also serve other ranks or its own centers.
      auto item = rows.emplace(key, Projection{});
      if (item.second) project_owned(key, p, table, item.first->second);
      encode(item.first->second, replies[rank]);
    }
  }
  auto received = edge_run::exchange(replies, edge_run::ResponseBytes);
  for (int rank = 0; rank < _num_workers; ++rank) {
    size_t i = 0;
    for (Word key : requests[rank]) {
      int schema = edge_run::unpack_ids(key).first;
      decode(rows.at(key), p.schemas[schema].slices.size(), received[rank], i);
    }
  }
  return rows;
}

inline void record(edge_run::Footprint &group, int id, const Schema &s, const Lists &lists) {
  group.vertices.insert(id);
  for (const auto &e : s.fixed) group.fact(id, e.d, e.el, e.id);
  for (size_t j = 0; j < lists.size(); ++j)
    for (int dst : lists[j]) group.fact(id, s.slices[j].first, s.slices[j].second, dst);
}
inline void footprint(const Plan &p, const std::vector<Center> &centers, size_t begin, size_t end,
                      const Cache &rows) {
  edge_run::Footprint group;
  std::unordered_set<Word> seen;
  for (size_t i = begin; i < end; ++i) {
    const auto &center = centers[i];
    record(group, center.id, p.pivot, center.lists);
    for (const auto &need : p.requests)
      for (int id : center.lists[need.first]) {
        Word key = edge_run::pack_ids(need.second, id);
        if (!seen.insert(key).second) continue;
        const auto &row = rows.at(key);
        if (row.valid) record(group, id, p.schemas[need.second], row.lists);
      }
  }
  // Census the eligible projections, including facts rejected by the join.
  edge_run::accumulate(group);
}

// A later correlation or independent component can contribute zero even if
// an earlier subtotal exceeded the public result width.
struct Count {
  Word value;
  bool overflow;
  Count(Word n = 0, bool over = false) : value(n), overflow(over) {}
  bool zero() const { return value == 0 && !overflow; }
};
inline Count product(Count a, Count b) {
  if (a.zero() || b.zero()) return 0;
  if (a.overflow || b.overflow || (b.value > 1 && a.value > std::numeric_limits<Word>::max() / b.value))
    return Count(0, true);
  return a.value * b.value;
}
inline void sum(Count &total, Count term) {
  if (total.overflow) return;
  if (term.overflow || term.value > std::numeric_limits<Word>::max() - total.value)
    total = Count(0, true);
  else total.value += term.value;
}
inline Count leaf_count(const std::vector<int> &leaves, const Lists &lists) {
  Count factor = 1;
  for (int slot : leaves) factor = product(factor, lists[slot].size());
  return factor;
}
struct Choice { int id; const Projection *row; Count weight; };
using Domains = std::vector<std::vector<Choice>>;
inline bool contains(const std::vector<int> &ids, int target) {
  auto pos = std::lower_bound(ids.begin(), ids.end(), target, [](int a, int b) {
    edge_run::add(edge_run::ProbeItems);
    return a < b;
  });
  if (pos == ids.end()) return false;
  edge_run::add(edge_run::ProbeItems);
  return *pos == target;
}
inline Count join(const Plan &p, const Component &part, size_t depth, const Domains &domains,
                  std::vector<const Choice *> &bound, bool first_only = false) {
  int role = part.order[depth];
  const auto &domain = domains[role];
  const auto &links = p.cores[role].links;
  const Link *guide = nullptr;
  size_t length = domain.size();
  for (const auto &link : links) {
    if (link.outgoing || !bound[link.other]) continue;
    size_t n = bound[link.other]->row->at(link.slot).size();
    if (n < length) { length = n; guide = &link; }
  }
  Count count = 0;
  auto visit = [&](const Choice &c) {
    for (const auto &link : links) {
      auto *other = bound[link.other];
      if (!other || &link == guide) continue;
      const auto &src = link.outgoing ? c : *other;
      int dst = link.outgoing ? other->id : c.id;
      edge_run::add(edge_run::Intersections);
      if (!contains(src.row->at(link.slot), dst)) return;
    }
    if (depth + 1 == part.order.size()) { sum(count, c.weight); return; }
    bound[role] = &c;
    sum(count, product(c.weight, join(p, part, depth + 1, domains, bound, first_only)));
    bound[role] = nullptr;
  };
  if (guide) {
    edge_run::add(edge_run::Intersections);
    for (int id : bound[guide->other]->row->at(guide->slot)) {
      auto pos = std::lower_bound(domain.begin(), domain.end(), id, [](const Choice &c, int target) {
        edge_run::add(edge_run::ProbeItems);
        return c.id < target;
      });
      if (pos == domain.end()) continue;
      edge_run::add(edge_run::ProbeItems);
      if (pos->id == id) visit(*pos);
      if (first_only && !count.zero()) break;
    }
  } else {
    for (const auto &c : domain) {
      visit(c);
      if (first_only && !count.zero()) break;
    }
  }
  return count;
}

inline Count count_center(const Plan &p, const Center &center, const Cache &rows, Domains &domains,
                          std::vector<const Choice *> &bound) {
  Count count = 1;
  for (const auto &part : p.components) {
    Count factor = 0;
    for (int r : part.order) {
      const auto &core = p.cores[r];
      auto &domain = domains[r];
      domain.clear();
      for (int id : center.lists[core.at_pivot]) {
        const Projection *row = nullptr;
        Count weight = 1;
        if (core.schema >= 0) {
          row = &rows.at(edge_run::pack_ids(core.schema, id));
          if (!row->valid) continue;
          weight = leaf_count(core.leaves, row->lists);
        }
        if (part.order.size() == 1) sum(factor, weight);
        else domain.push_back({id, row, weight});
      }
      if (part.order.size() > 1 && domain.empty()) return 0;
    }
    if (part.order.size() > 1) factor = join(p, part, 0, domains, bound);
    if (factor.zero()) return 0;
    for (size_t i = 0; i < part.copies; ++i) count = product(count, factor);
  }
  return product(count, leaf_count(p.leaves, center.lists));
}

// The reducer builds a self-contained task from the raw projections. Each core
// role has its own domain even when two roles use the same pivot property.
struct Spoke { int id; Projection row; };
struct ReducedCenter { Center pivot; std::vector<std::vector<Spoke>> spokes; };

struct ReducedLayout {
  std::vector<int> pivot_leaves;
  std::vector<std::vector<bool>> is_leaf;
  std::vector<std::vector<std::vector<int>>> targets;
  std::vector<size_t> edge_counts;
  explicit ReducedLayout(const Plan &p) : pivot_leaves(p.leaves), is_leaf(p.cores.size()), targets(p.cores.size()) {
    std::sort(pivot_leaves.begin(), pivot_leaves.end());
    pivot_leaves.erase(std::unique(pivot_leaves.begin(), pivot_leaves.end()), pivot_leaves.end());
    for (const auto &part : p.components) {
      size_t edges = 0;
      for (int r : part.order) {
        const auto &core = p.cores[r];
        if (core.schema >= 0) {
          is_leaf[r].resize(p.schemas[core.schema].slices.size());
          targets[r].resize(is_leaf[r].size());
        }
        for (int slot : core.leaves) is_leaf[r][slot] = true;
        for (const auto &link : core.links) if (link.outgoing) {
          ++edges;
          targets[r][link.slot].push_back(link.other);
        }
      }
      edge_counts.push_back(edges);
    }
  }
};

// Emit an index in the target domain for each common ID. The source side
// always supplies an outgoing predicate slice, including for incoming joins.
template <class Emit>
inline void overlap(const std::vector<int> &ids, const std::vector<Choice> &target, Emit emit) {
  edge_run::add(edge_run::Intersections);
  if (ids.size() < target.size()) {
    for (int id : ids) {
      auto pos = std::lower_bound(target.begin(), target.end(), id, [](const Choice &c, int x) {
        edge_run::add(edge_run::ProbeItems);
        return c.id < x;
      });
      if (pos == target.end()) continue;
      edge_run::add(edge_run::ProbeItems);
      if (pos->id == id) emit(static_cast<size_t>(pos - target.begin()));
    }
  } else {
    for (size_t i = 0; i < target.size(); ++i)
      if (contains(ids, target[i].id)) emit(i);
  }
}

inline bool semijoin(std::vector<Choice> &sources, int slot, std::vector<Choice> &targets) {
  std::vector<char> keep(targets.size());
  size_t count = 0;
  for (const auto &source : sources) {
    bool supported = false;
    overlap(source.row->at(slot), targets, [&](size_t i) { keep[i] = true; supported = true; });
    if (supported) sources[count++] = source;
  }
  bool changed = count != sources.size();
  sources.resize(count);
  count = 0;
  for (size_t i = 0; i < keep.size(); ++i)
    if (keep[i]) targets[count++] = targets[i];
  changed |= count != targets.size();
  targets.resize(count);
  return changed;
}

// Short lists stay inline. Wide lists belong to the live tasks that use them.
// Weak references allow a partly filled group to share across MPI windows
// without turning the pool into a cache of every list seen during the query.
static const size_t share_at = 32;
struct ListDigest {
  Word hash = 14695981039346656037ULL;
  size_t size = 0;
  void add(int id) { hash = (hash ^ static_cast<uint32_t>(id)) * 1099511628211ULL; ++size; }
};
struct ListPool {
  using Weak = std::weak_ptr<const IdList>;
  std::map<std::tuple<int, EdgeDirect, int>, Weak> complete;
  std::unordered_multimap<Word, Weak> by_hash;

  template <class Equal> SharedList find(const ListDigest &d, Equal equal) {
    auto range = by_hash.equal_range(d.hash);
    for (auto i = range.first; i != range.second; ++i) {
      auto list = i->second.lock();
      if (list && list->size() == d.size && equal(*list)) return list;
    }
    return {};
  }
  SharedList publish(const ListDigest &d, IdList &ids) {
    auto list = std::make_shared<const IdList>(std::move(ids));
    by_hash.emplace(d.hash, list);
    return list;
  }
  SharedList intern(IdList &ids) {
    ListDigest d;
    for (int id : ids) d.add(id);
    auto old = find(d, [&](const IdList &other) { return ids == other; });
    if (!old) return publish(d, ids);
    IdList().swap(ids);
    return old;
  }
  SharedList full(int id, const Slice &slice, Projection &raw, size_t slot) {
    if (!raw.shared.empty() && raw.shared[slot]) return raw.shared[slot];
    auto &known = complete[std::make_tuple(id, slice.first, slice.second)];
    auto payload = known.lock();
    if (payload) IdList().swap(raw.lists[slot]);
    else { payload = intern(raw.lists[slot]); known = payload; }
    raw.retain(slot, payload);
    return payload;
  }
  template <class Map> static void prune(Map &cache) {
    for (auto i = cache.begin(); i != cache.end();)
      if (i->second.expired()) i = cache.erase(i); else ++i;
  }
  void prune() { prune(complete); prune(by_hash); }
};

// Multiple constraints on the same outgoing property retain the union of
// their compatible targets. Emit a sorted set without allocating that union.
template <class Emit>
inline void visit_subset(const IdList &source, const std::vector<int> &roles, const Domains &domains, Emit emit) {
  if (roles.size() == 1) {
    const auto &target = domains[roles.front()];
    overlap(source, target, [&](size_t i) { emit(target[i].id); });
    return;
  }
  for (int id : source) {
    for (int role : roles) {
      const auto &target = domains[role];
      edge_run::add(edge_run::Intersections);
      auto pos = std::lower_bound(target.begin(), target.end(), id, [](const Choice &c, int x) {
        edge_run::add(edge_run::ProbeItems);
        return c.id < x;
      });
      if (pos != target.end()) {
        edge_run::add(edge_run::ProbeItems);
        if (pos->id == id) { emit(id); break; }
      }
    }
  }
}

inline void retain_slot(Projection &out, size_t slot, int id, const Slice &slice, Projection &raw,
                        bool leaf, const std::vector<int> &targets, const Domains &domains, ListPool &pool) {
  const auto &source = raw.at(slot);
  auto &inline_ids = out.lists[slot];
  if (leaf) {
    if (source.size() < share_at) inline_ids = source;
    else out.retain(slot, pool.full(id, slice, raw, slot));
    return;
  }
  if (source.size() < share_at) {
    visit_subset(source, targets, domains, [&](int x) { inline_ids.push_back(x); });
    return;
  }
  ListDigest d;
  visit_subset(source, targets, domains, [&](int x) {
    d.add(x);
    if (d.size < share_at) inline_ids.push_back(x);
  });
  if (d.size < share_at) return;
  IdList().swap(inline_ids);
  if (d.size == source.size()) { out.retain(slot, pool.full(id, slice, raw, slot)); return; }
  // On a digest hit, compare every ID with the candidate payload before
  // sharing it. Repeated subsets never materialize another degree-sized list.
  auto prior = pool.find(d, [&](const IdList &known) {
    size_t i = 0; bool equal = true;
    visit_subset(source, targets, domains, [&](int x) { equal &= known[i++] == x; });
    return equal;
  });
  if (!prior) {
    IdList retained;
    retained.reserve(d.size);
    visit_subset(source, targets, domains, [&](int x) { retained.push_back(x); });
    prior = pool.publish(d, retained);
  }
  out.retain(slot, prior);
}

inline bool reduce(const Plan &p, const ReducedLayout &layout, Center &center, Cache &rows,
                   Domains &domains, std::vector<const Choice *> &bound, ReducedCenter &task, ListPool &pool) {
  for (size_t i = 0; i < p.components.size(); ++i) {
    const auto &part = p.components[i];
    for (int r : part.order) {
      const auto &core = p.cores[r];
      auto &domain = domains[r];
      domain.clear();
      for (int id : center.lists[core.at_pivot]) {
        const Projection *row = core.schema < 0 ? nullptr : &rows.at(edge_run::pack_ids(core.schema, id));
        if (!row || row->valid) domain.push_back({id, row, 1});
      }
      if (domain.empty()) return false;
    }
    bool changed;
    do {
      changed = false;
      for (int r : part.order) {
        for (const auto &link : p.cores[r].links) {
          if (!link.outgoing) continue;
          changed |= semijoin(domains[r], link.slot, domains[link.other]);
          if (domains[r].empty()) return false;
        }
      }
    } while (changed && layout.edge_counts[i] > 1);
    // On a tree, nonempty arc-consistent domains suffice. For a cyclic
    // component require one consistent witness before publishing the task.
    if (layout.edge_counts[i] >= part.order.size() && join(p, part, 0, domains, bound, true).zero())
      return false;
  }

  task.pivot.id = center.id;
  task.pivot.lists.resize(p.pivot.slices.size());
  for (int s : layout.pivot_leaves) task.pivot.lists[s] = std::move(center.lists[s]);
  task.spokes.resize(p.cores.size());
  for (const auto &part : p.components) {
    for (int r : part.order) {
      const auto &core = p.cores[r];
      auto &spokes = task.spokes[r];
      spokes.reserve(domains[r].size());
      for (const auto &c : domains[r]) {
        Spoke spoke{c.id, {}};
        spoke.row.valid = true;
        if (c.row) {
          auto &raw = rows.at(edge_run::pack_ids(core.schema, c.id));
          const auto &channels = p.schemas[core.schema].slices;
          spoke.row.lists.resize(channels.size());
          for (size_t s = 0; s < channels.size(); ++s)
            retain_slot(spoke.row, s, c.id, channels[s], raw, layout.is_leaf[r][s], layout.targets[r][s], domains, pool);
        }
        spokes.push_back(std::move(spoke));
      }
    }
  }
  return true;
}

using SeenSlices = std::set<std::tuple<int, EdgeDirect, int, std::uintptr_t>>;
inline void record_task(const Plan &p, const ReducedCenter &task, edge_run::Footprint &group,
                        SeenSlices *seen = nullptr) {
  record(group, task.pivot.id, p.pivot, task.pivot.lists);
  for (size_t i = 0; i < task.spokes.size(); ++i) {
    const auto &core = p.cores[i];
    const auto &slice = p.pivot.slices[core.at_pivot];
    for (const auto &spoke : task.spokes[i]) {
      group.fact(task.pivot.id, slice.first, slice.second, spoke.id);
      if (core.schema < 0) continue;
      const auto &schema = p.schemas[core.schema];
      for (const auto &e : schema.fixed) group.fact(spoke.id, e.d, e.el, e.id);
      for (size_t s = 0; s < schema.slices.size(); ++s) {
        const auto &ids = spoke.row.at(s);
        auto key = schema.slices[s];
        if (seen && !spoke.row.shared.empty() && spoke.row.shared[s] &&
            !seen->emplace(spoke.id, key.first, key.second, reinterpret_cast<std::uintptr_t>(&ids)).second) continue;
        for (int dst : ids) group.fact(spoke.id, key.first, key.second, dst);
      }
    }
  }
}

inline Count count_task(const Plan &p, const ReducedCenter &task, Domains &domains,
                        std::vector<const Choice *> &bound) {
  Count count = leaf_count(p.leaves, task.pivot.lists);
  for (const auto &part : p.components) {
    Count factor = 0;
    for (int r : part.order) {
      auto &domain = domains[r];
      domain.clear();
      for (const auto &spoke : task.spokes[r]) {
        Count weight = 1;
        for (int slot : p.cores[r].leaves) weight = product(weight, spoke.row.at(slot).size());
        if (part.order.size() == 1) sum(factor, weight);
        else domain.push_back({spoke.id, &spoke.row, weight});
      }
    }
    if (part.order.size() > 1) factor = join(p, part, 0, domains, bound);
    for (size_t i = 0; i < part.copies; ++i) count = product(count, factor);
  }
  return count;
}

// A packet-local dictionary transmits a wide immutable payload once, then
// uses one reference word wherever more centers on that destination need it.
using SentLists = std::unordered_map<const IdList *, size_t>;
using ReceivedLists = std::vector<SharedList>;
static const Word list_reference = Word(1) << 63;
inline void encode_task(const Plan &p, const ReducedLayout &layout, const ReducedCenter &t,
                        std::vector<Word> &out, SentLists &sent) {
  out.push_back(static_cast<uint32_t>(t.pivot.id));
  for (int slot : layout.pivot_leaves) encode_ids(t.pivot.lists[slot], out);
  for (const auto &part : p.components) {
    for (int r : part.order) {
      out.push_back(t.spokes[r].size());
      for (const auto &spoke : t.spokes[r]) {
        out.push_back(static_cast<uint32_t>(spoke.id));
        for (size_t s = 0; s < spoke.row.lists.size(); ++s) {
          const auto &ids = spoke.row.at(s);
          if (ids.size() >= share_at) {
            auto item = sent.emplace(&ids, sent.size());
            if (!item.second) { out.push_back(list_reference | item.first->second); continue; }
          }
          encode_ids(ids, out);
        }
      }
    }
  }
}
inline ReducedCenter decode_task(const Plan &p, const ReducedLayout &layout,
                                 const std::vector<Word> &in, size_t &i, ReceivedLists &seen, ListPool &pool) {
  ReducedCenter t;
  t.pivot.id = static_cast<int32_t>(in.at(i++));
  t.pivot.lists.resize(p.pivot.slices.size());
  for (int slot : layout.pivot_leaves) decode_ids(t.pivot.lists[slot], in, i);
  t.spokes.resize(p.cores.size());
  for (const auto &part : p.components) {
    for (int r : part.order) {
      auto &spokes = t.spokes[r];
      spokes.resize(in.at(i++));
      for (auto &spoke : spokes) {
        spoke.id = static_cast<int32_t>(in.at(i++));
        spoke.row.valid = true;
        spoke.row.lists.resize(layout.is_leaf[r].size());
        for (size_t s = 0; s < spoke.row.lists.size(); ++s) {
          Word token = in.at(i);
          if (token & list_reference) { ++i; spoke.row.retain(s, seen.at(token ^ list_reference)); }
          else {
            auto &ids = spoke.row.lists[s];
            decode_ids(ids, in, i);
            if (ids.size() >= share_at) {
              seen.push_back(pool.intern(ids));
              spoke.row.retain(s, seen.back());
            }
          }
        }
      }
    }
  }
  return t;
}

inline size_t projected_facts(int id, const Lists &lists, const Schema &s) {
  size_t n = s.fixed_outside_slices;
  for (const auto &ids : lists) n += ids.size();
  // A self-loop may appear in both directional slices of this same row.
  for (int pred : s.reciprocal_predicates) {
    auto has_loop = [&](EdgeDirect d) {
      Slice key(d, pred);
      auto pos = std::lower_bound(s.slices.begin(), s.slices.end(), key);
      if (pos != s.slices.end() && *pos == key) {
        const auto &ids = lists[pos - s.slices.begin()];
        return std::binary_search(ids.begin(), ids.end(), id);
      }
      AdjItem loop{id, id, d, pred};
      return std::binary_search(s.fixed.begin(), s.fixed.end(), loop, edge_less);
    };
    if (has_loop(EdgeDirect::IN) && has_loop(EdgeDirect::OUT)) --n;
  }
  return n;
}
inline void record_preparation(const Plan &p, const std::vector<Center> &centers, const Cache &rows) {
  if (!edge_run::stats) return;
  // Snapshot of retained raw projections. Include replicas, owner rows served
  // to other ranks and rejected status rows (zero facts). Count a fact once
  // per projected row, including verified constants outside its slices.
  size_t n = 0;
  for (const auto &c : centers) n += projected_facts(c.id, c.lists, p.pivot);
  for (const auto &it : rows) {
    auto key = edge_run::unpack_ids(it.first);
    if (it.second.valid) n += projected_facts(key.second, it.second.lists, p.schemas[key.first]);
  }
  edge_run::add(edge_run::PreparationRows, centers.size() + rows.size());
  edge_run::add(edge_run::PreparationTriples, n);
  edge_run::rank_max_preparation_triples = std::max(edge_run::rank_max_preparation_triples, static_cast<Word>(n));
}

inline Word evaluate_reduced(const Plan &p, const std::vector<GMatchVertex *> &input,
                             const Table &table, size_t cap) {
  const size_t window = std::max<size_t>(512, cap);
  ReducedLayout layout(p);
  ListPool pool;
  Domains domains(p.cores.size());
  std::vector<const Choice *> bound(p.cores.size(), nullptr);
  std::map<Word, std::vector<ReducedCenter>> pending;
  Count total;
  auto finish = [&](bool last) {
    for (auto it = pending.begin(); it != pending.end();) {
      const auto &group = it->second;
      if (!last && group.size() < cap) { ++it; continue; }
      if (group.size() > cap) throw std::logic_error("reduced pivot group exceeds capacity");
      edge_run::add(edge_run::Groups);
      edge_run::add(edge_run::Seeds, group.size());
      edge_run::add(edge_run::JoinedGroups, group.size() > 1);
      edge_run::Footprint facts;
      SeenSlices seen;
      for (const auto &task : group) {
        sum(total, count_task(p, task, domains, bound));
        if (edge_run::footprints) record_task(p, task, facts, &seen);
      }
      if (edge_run::footprints) edge_run::accumulate(facts);
      it = pending.erase(it);
    }
  };
  size_t next = 0;
  Word start = 0;
  int tail_owner = 0;
  Lists scratch;
  while (true) {
    pool.prune();
    std::vector<ReducedCenter> tasks;
    {
      std::vector<Center> centers;
      while (next < input.size() && centers.size() < window) {
        auto *v = input[next++];
        if (project(*v, p.pivot, scratch)) centers.push_back({v->id, std::move(scratch)});
      }
      // A rejected last input can leave partial slices in the reusable row.
      // Release it with the rest of this window's preparation workspace.
      Lists().swap(scratch);
      int any = !centers.empty();
      if (_num_workers > 1) MPI_Allreduce(MPI_IN_PLACE, &any, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
      if (!any) break;
      auto rows = fetch(p, centers, table);
      record_preparation(p, centers, rows);
      for (auto &c : centers) {
        ReducedCenter t;
        if (reduce(p, layout, c, rows, domains, bound, t, pool)) tasks.push_back(std::move(t));
      }
      for (auto &domain : domains) domain.clear();
    } // Raw center and spoke projections are released before task execution.

    Word local = tasks.size();
    std::vector<Word> ends(_num_workers, local);
    if (_num_workers > 1)
      MPI_Allgather(&local, 1, MPI_UNSIGNED_LONG_LONG, ends.data(), 1, MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD);
    Word end = start;
    for (auto &rank_end : ends) { end += rank_end; rank_end = end; }
    if (end == start) continue; // Another raw window may have viable pivots.
    auto owner = [&](Word group) {
      Word first = group * cap;
      if (first < start) return tail_owner;
      Word middle = first + (std::min<Word>(cap, end - first) - 1) / 2;
      return static_cast<int>(std::upper_bound(ends.begin(), ends.end(), middle) - ends.begin());
    };
    Word index = _my_rank ? ends[_my_rank - 1] : start;
    edge_run::Packets routed(_num_workers);
    std::vector<SentLists> sent(_num_workers);
    for (auto &t : tasks) {
      Word group = index++ / cap;
      int dest = owner(group);
      if (dest == _my_rank) pending[group].push_back(std::move(t));
      else {
        routed[dest].push_back(group);
        encode_task(p, layout, t, routed[dest], sent[dest]);
      }
    }
    tasks.clear(); // Destroy source copies after moving or encoding their payloads.
    if (_num_workers > 1) {
      for (const auto &packet : edge_run::exchange(routed, edge_run::RouteBytes)) {
        ReceivedLists seen;
        for (size_t i = 0; i < packet.size();) {
          Word group = packet.at(i++);
          pending[group].push_back(decode_task(p, layout, packet, i, seen, pool));
        }
      }
    }
    if (end % cap) tail_owner = owner((end - 1) / cap);
    start = end;
    finish(false);
  }
  finish(true);
  edge_run::flush();
  if (total.overflow) throw std::overflow_error("pivot result count exceeds unsigned long long");
  return total.value;
}

inline Word evaluate(const Plan &p, const std::vector<GMatchVertex *> &owned_centers,
                     const Table &local_table, size_t cap, bool reduced = false) {
  if (!cap) throw std::invalid_argument("pivot group capacity must be positive");
  if (reduced) return evaluate_reduced(p, owned_centers, local_table, cap);
  // Each rank stages whole groups covering up to max(512, cap) eligible
  // centers. Spoke storage depends on the distinct requested IDs and their
  // projected degrees, including requests serviced for other ranks.
  const size_t window_size = cap >= 512 ? cap : (512 / cap) * cap;
  const bool distributed = _num_workers > 1 && !p.requests.empty();
  size_t next = 0;
  Count total = 0;
  Lists scratch;
  Domains domains(p.cores.size());
  std::vector<const Choice *> bound(p.cores.size(), nullptr);
  while (true) {
    std::vector<Center> centers;
    centers.reserve(std::min(window_size, owned_centers.size() - next));
    while (next < owned_centers.size() && centers.size() < window_size) {
      const auto *v = owned_centers[next++];
      if (project(*v, p.pivot, scratch)) centers.push_back({v->id, std::move(scratch)});
    }
    int any = !centers.empty();
    if (distributed) MPI_Allreduce(MPI_IN_PLACE, &any, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
    if (!any) break;
    auto rows = fetch(p, centers, local_table);
    record_preparation(p, centers, rows);
    for (size_t begin = 0; begin < centers.size();) {
      size_t n = std::min(cap, centers.size() - begin);
      // Seeds are eligible pivots. CandidateRows includes every input pivot
      // inspected and each distinct owned spoke projection built per window.
      edge_run::add(edge_run::Seeds, n);
      edge_run::add(edge_run::Groups);
      edge_run::add(edge_run::JoinedGroups, n > 1);
      if (edge_run::footprints) footprint(p, centers, begin, begin + n, rows);
      for (size_t i = begin; i < begin + n; ++i)
        sum(total, count_center(p, centers[i], rows, domains, bound));
      begin += n;
    }
  }
  edge_run::flush();
  if (total.overflow) throw std::overflow_error("pivot result count exceeds unsigned long long");
  return total.value;
}
} // namespace pivot_match
