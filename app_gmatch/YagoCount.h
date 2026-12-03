#pragma once

#include "YagoPlan.h"
#include "PivotMatch.h"

namespace yago_match {
namespace detail {
using edge_run::Word;
using pivot_match::Count;
using pivot_match::product;
using pivot_match::sum;

struct Names {
  Word first = 0, second = 0;
  void observe(const Plan &p, int predicate) {
    if (predicate == p.name) ++first;
    if (p.kind != Kind::Q4 && predicate == p.other_name) ++second;
  }
  Count weight(const Plan &p) const {
    return p.kind == Kind::Q4 ? Count(first) : product(first, second);
  }
};

struct Center {
  const GMatchVertex *vertex;
  std::vector<int> births, links, other_links;
  Names names;
  explicit Center(const GMatchVertex *v) : vertex(v) {}
};

inline EdgeDirect link_direction(const Plan &p) {
  return p.kind == Kind::Q4 && p.incoming ? EdgeDirect::IN : EdgeDirect::OUT;
}

inline size_t required_outgoing(const Plan &p) {
  std::vector<int> channels{p.birth};
  if (p.reciprocal || link_direction(p) == EdgeDirect::OUT) channels.push_back(p.link);
  if (p.kind == Kind::Q2) channels.push_back(p.other_link);
  if (!p.late_names) {
    channels.push_back(p.name);
    if (p.kind != Kind::Q4) channels.push_back(p.other_name);
  }
  std::sort(channels.begin(), channels.end());
  return std::unique(channels.begin(), channels.end()) - channels.begin();
}

inline bool read_center(const Plan &p, size_t min_out, Center &row) {
  const auto &adj = row.vertex->value.adj;
  edge_run::add(edge_run::CandidateRows);
  const auto direction = link_direction(p);
  if (static_cast<size_t>(row.vertex->value.outAdjSize) < min_out ||
      ((p.reciprocal || direction == EdgeDirect::IN) && !row.vertex->value.inAdjSize)) return false;
  edge_run::add(edge_run::ListBuilds, p.kind == Kind::Q2 ? 3 : 2);
  edge_run::add(edge_run::ScanItems, adj.size());
  int last_partner = -1;
  EdgeDirect last_direction = EdgeDirect::OUT;
  for (const auto &e : adj) {
    if (e.el == p.link) {
      if (p.reciprocal) {
        // Both direction entries for the same RDF term occur together in the
        // link slice of the sorted adjacency, even for a self-marriage.
        if (e.id == last_partner && e.d != last_direction && (!p.pair_once || row.vertex->id <= e.id))
          row.links.push_back(e.id);
        last_partner = e.id;
        last_direction = e.d;
      } else if (e.d == direction) row.links.push_back(e.id);
    }
    if (e.d != EdgeDirect::OUT) continue;
    if (e.el == p.birth) row.births.push_back(e.id);
    if (p.kind == Kind::Q2 && e.el == p.other_link) row.other_links.push_back(e.id);
    if (!p.late_names) row.names.observe(p, e.el);
  }
  return !row.births.empty() && !row.links.empty() &&
         (p.kind != Kind::Q2 || !row.other_links.empty()) &&
         (p.late_names || (row.names.first && (p.kind == Kind::Q4 || row.names.second)));
}

struct Peer {
  std::vector<int> births;
  Word names = 0;
  std::vector<int> name_ids; // Optional RDF footprint only.
  bool requested = false, projected = false;
};
using Peers = std::unordered_map<int, Peer>;

inline void read_peer(const Plan &p, int id, const pivot_match::Table &table, Peer &peer) {
  if (peer.projected) {
    edge_run::add(edge_run::MemoHits);
    return;
  }
  peer.projected = true;
  auto found = table.find(id);
  if (found == table.end()) return;
  const auto &adj = found->second->value.adj;
  edge_run::add(edge_run::CandidateRows);
  if (!found->second->value.outAdjSize) return;
  edge_run::add(edge_run::ScanItems, adj.size());
  edge_run::add(edge_run::ListBuilds);
  for (const auto &e : adj) {
    if (e.d != EdgeDirect::OUT) continue;
    if (e.el == p.birth) peer.births.push_back(e.id);
    if (p.kind == Kind::Q4 && e.el == p.name) {
      ++peer.names;
      if (edge_run::footprints) peer.name_ids.push_back(e.id);
    }
  }
}

// Both Q2 relations draw from one cache. A Q4 lookup returns the birth list
// and name count together. A peer is projected once at its owner per wave,
// including when the owner's own centers also reference it.
inline Peers fetch_peers(const Plan &p, const std::vector<Center> &centers,
                         const pivot_match::Table &table) {
  Peers peers;
  DefaultHash<VertexID> owner;
  edge_run::Packets requests(_num_workers);
  auto request = [&](int id) {
    auto &peer = peers[id];
    if (peer.requested) {
      edge_run::add(edge_run::MemoHits);
      return;
    }
    peer.requested = true;
    int rank = _num_workers == 1 ? _my_rank : owner(id);
    if (rank == _my_rank) read_peer(p, id, table, peer);
    else requests[rank].push_back(id);
  };
  for (const auto &row : centers) {
    for (int id : row.links) request(id);
    for (int id : row.other_links) request(id);
  }
  if (_num_workers == 1) return peers;
  auto incoming = edge_run::exchange(requests, edge_run::RouteBytes);
  edge_run::Packets replies(_num_workers);
  const bool census_names = edge_run::footprints && p.kind == Kind::Q4;
  edge_run::Packets provenance(census_names ? _num_workers : 0);
  for (int r = 0; r < _num_workers; ++r) {
    for (Word id : incoming[r]) {
      auto &peer = peers[id];
      read_peer(p, id, table, peer);
      pivot_match::encode_ids(peer.births, replies[r]);
      if (p.kind == Kind::Q4) replies[r].push_back(peer.names);
      if (census_names) pivot_match::encode_ids(peer.name_ids, provenance[r]);
    }
  }
  auto received = edge_run::exchange(replies, edge_run::ResponseBytes);
  // Diagnostic name IDs travel separately from the measured query payload.
  if (census_names) provenance = edge_run::exchange(provenance, edge_run::Metrics);
  for (int r = 0; r < _num_workers; ++r) {
    size_t pos = 0, census_pos = 0;
    for (Word id : requests[r]) {
      auto &peer = peers.at(id);
      pivot_match::decode_ids(peer.births, received[r], pos);
      if (p.kind == Kind::Q4) peer.names = received[r].at(pos++);
      if (census_names) pivot_match::decode_ids(peer.name_ids, provenance[r], census_pos);
    }
  }
  return peers;
}

// Adjacencies are deduplicated RDF triples, sorted by neighbor ID at load.
template <class Visit>
inline void common_births(const std::vector<int> &center, const std::vector<int> &peer,
                          Visit visit) {
  size_t i = 0, j = 0, probes = 0;
  while (i < center.size() && j < peer.size()) {
    ++probes;
    if (center[i] < peer[j]) ++i;
    else if (peer[j] < center[i]) ++j;
    else { visit(i); ++i; ++j; }
  }
  edge_run::add(edge_run::Intersections);
  edge_run::add(edge_run::ProbeItems, probes);
}

inline Count peer_factor(const Plan &p, const Center &row, const Peers &peers) {
  Count factor;
  if (p.kind == Kind::Q2) {
    // For a city c, every peer from the first relation joins every peer
    // from the second there. The same RDF term may fill both roles.
    std::vector<Word> first(row.births.size(), 0);
    for (int id : row.links)
      common_births(row.births, peers.at(id).births, [&](size_t i) { ++first[i]; });
    if (std::none_of(first.begin(), first.end(), [](Word n) { return n != 0; })) return factor;
    for (int id : row.other_links)
      common_births(row.births, peers.at(id).births, [&](size_t i) { sum(factor, first[i]); });
  } else {
    for (int id : row.links) {
      const auto &peer = peers.at(id);
      Word cities = 0;
      common_births(row.births, peer.births, [&](size_t) { ++cities; });
      Count term = p.kind == Kind::Q4 ? product(cities, peer.names) : Count(cities);
      if (p.pair_once && id != row.vertex->id) term = product(term, 2);
      sum(factor, term);
    }
  }
  return factor;
}

inline void record_center(edge_run::Footprint &facts, const Plan &p, const Center &row,
                          bool read_names) {
  int id = row.vertex->id;
  for (int city : row.births) facts.fact(id, EdgeDirect::OUT, p.birth, city);
  for (int peer : row.links) {
    facts.fact(id, link_direction(p), p.link, peer);
    if (p.reciprocal) facts.fact(id, reverse_direction(link_direction(p)), p.link, peer);
  }
  for (int peer : row.other_links) facts.fact(id, EdgeDirect::OUT, p.other_link, peer);
  if (read_names)
    for (const auto &e : row.vertex->value.adj)
      if (e.d == EdgeDirect::OUT && (e.el == p.name || (p.kind != Kind::Q4 && e.el == p.other_name)))
        facts.fact(id, e.d, e.el, e.id);
}

inline Count social(const Plan &p, const std::vector<GMatchVertex *> &candidates,
                    const pivot_match::Table &table, size_t cap) {
  Count total;
  size_t next = 0;
  const size_t min_out = required_outgoing(p);
  for (;;) {
    std::vector<Center> group;
    group.reserve(std::min(cap, candidates.size() - next));
    while (next < candidates.size() && group.size() < cap) {
      Center row(candidates[next++]);
      if (read_center(p, min_out, row)) group.push_back(std::move(row));
    }
    int any = !group.empty();
    if (_num_workers > 1) MPI_Allreduce(MPI_IN_PLACE, &any, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
    if (!any) break;
    auto peers = fetch_peers(p, group, table);
    if (group.empty()) continue; // This rank may have just served other ranks.
    edge_run::add(edge_run::Seeds, group.size());
    edge_run::add(edge_run::Groups);
    edge_run::add(edge_run::JoinedGroups, group.size() > 1);
    edge_run::Footprint facts;
    for (auto &row : group) {
      Count factor = peer_factor(p, row, peers);
      if (p.late_names && !factor.zero()) {
        const auto &adj = row.vertex->value.adj;
        edge_run::add(edge_run::ScanItems, adj.size());
        for (const auto &e : adj)
          if (e.d == EdgeDirect::OUT) row.names.observe(p, e.el);
      }
      sum(total, product(factor, row.names.weight(p)));
      if (edge_run::footprints) record_center(facts, p, row, !p.late_names || !factor.zero());
    }
    if (edge_run::footprints) {
      for (const auto &item : peers) {
        const auto &peer = item.second;
        if (!peer.requested) continue;
        for (int city : peer.births) facts.fact(item.first, EdgeDirect::OUT, p.birth, city);
        for (int name : peer.name_ids) facts.fact(item.first, EdgeDirect::OUT, p.name, name);
      }
      edge_run::accumulate(facts);
    }
  }
  return total;
}

struct Film {
  Count weight;
  bool joined = false;
};

inline Count actor_push(const Plan &p, const std::vector<GMatchVertex *> &actors) {
  std::unordered_map<int, Film> films;
  std::vector<int> credits;
  const int min_out = p.name == p.link ? 1 : 2;
  for (const auto *actor : actors) {
    credits.clear();
    Word names = 0;
    const auto &adj = actor->value.adj;
    edge_run::add(edge_run::CandidateRows);
    if (actor->value.outAdjSize < min_out) continue;
    edge_run::add(edge_run::ScanItems, adj.size());
    edge_run::add(edge_run::ListBuilds);
    for (const auto &e : adj) {
      if (e.d != EdgeDirect::OUT) continue;
      if (e.el == p.name) ++names;
      if (e.el == p.link) credits.push_back(e.id);
    }
    if (names)
      for (int id : credits) sum(films[id].weight, names);
  }

  // A seed in this reduction is one rank's positive or overflowed film
  // partial. Keep local-owner partials in place and send one pair per remote
  // film. The high half of the film word carries the checked-count status.
  edge_run::add(edge_run::Seeds, films.size());
  if (_num_workers > 1) {
    DefaultHash<VertexID> owner;
    edge_run::Packets outgoing(_num_workers);
    for (auto it = films.begin(); it != films.end();) {
      int rank = owner(it->first);
      if (rank == _my_rank) { ++it; continue; }
      const Count &partial = it->second.weight;
      auto &packet = outgoing[rank];
      packet.push_back(edge_run::pack_ids(partial.overflow, it->first));
      packet.push_back(partial.value);
      it = films.erase(it);
    }
    auto incoming = edge_run::exchange(outgoing, edge_run::RouteBytes);
    for (const auto &packet : incoming) {
      for (size_t i = 0; i < packet.size(); i += 2) {
        auto tag = edge_run::unpack_ids(packet[i]);
        auto &film = films[tag.second];
        if (!film.weight.zero()) film.joined = true;
        sum(film.weight, Count(packet[i + 1], tag.first != 0));
      }
    }
  }
  // The two independent actor/name roles range over the same film relation.
  // Ordered pairs include repeated actors and repeated names.
  Count total;
  edge_run::add(edge_run::Groups, films.size());
  for (const auto &entry : films) {
    const auto &film = entry.second;
    edge_run::add(edge_run::JoinedGroups, film.joined);
    sum(total, product(film.weight, film.weight));
  }
  return total;
}
} // namespace detail

inline edge_run::Word evaluate(const Plan &plan, const std::vector<GMatchVertex *> &candidates,
                               const pivot_match::Table &table, size_t cap) {
  if (!cap) throw std::invalid_argument("YAGO group capacity must be positive");
  auto total = plan.kind == Kind::Q3 ? detail::actor_push(plan, candidates)
                                     : detail::social(plan, candidates, table, cap);
  edge_run::flush();
  if (total.overflow) throw std::overflow_error("YAGO result exceeds unsigned long long");
  return total.value;
}
} // namespace yago_match
