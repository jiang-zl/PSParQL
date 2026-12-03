#pragma once

#include "LocalStar.h"
#include "PivotMatch.h"
#include <numeric>

namespace packed_star {
using Word = edge_run::Word;

// The schema supplies directions, predicates and fixed RDF terms on every rank.
// When each slice has one witness, pack the center and all witness IDs in pairs.
// RDF dictionary IDs are nonnegative, leaving -1 for rows with variable lengths.
inline void write_row(int center, const pivot_match::Projection &row, std::vector<Word> &out) {
  for (const auto &ids : row.lists) {
    if (ids.size() == 1) continue;
    out.push_back(edge_run::pack_ids(center, -1));
    pivot_match::encode(row, out);
    return;
  }
  out.push_back(edge_run::pack_ids(center, row.lists.empty() ? 0 : row.lists.front().front()));
  for (size_t i = 1; i < row.lists.size(); i += 2)
    out.push_back(edge_run::pack_ids(row.lists[i].front(), i + 1 < row.lists.size() ? row.lists[i+1].front() : 0));
}

inline int read_row(const std::vector<Word> &in, size_t &i, size_t width, pivot_match::Projection &row) {
  const auto header = edge_run::unpack_ids(in.at(i++));
  if (header.second < 0) {
    for (auto &ids : row.lists) ids.clear();
    pivot_match::decode(row, width, in, i);
    return header.first;
  }
  row.valid = true;
  row.lists.resize(width);
  if (width) {
    row.lists[0].assign(1, header.second);
    for (size_t slot = 1; slot < width; slot += 2) {
      auto pair = edge_run::unpack_ids(in.at(i++));
      row.lists[slot].assign(1, pair.first);
      if (slot + 1 < width) row.lists[slot + 1].assign(1, pair.second);
    }
  }
  return header.first;
}

inline void count_group(const local_star::Plan &plan, const pivot_match::Schema &schema,
                        const std::vector<int> &leaves, const std::vector<Word> &packet,
                        size_t size, pivot_match::Count &total) {
  if (!size) return;
  edge_run::add(edge_run::Groups);
  edge_run::add(edge_run::Seeds, size);
  edge_run::add(edge_run::JoinedGroups, size > 1);
  edge_run::Footprint retained;
  pivot_match::Projection row;
#ifdef PSPARQL_TRACE_BINDINGS
  local_star::Lists ordered(leaves.size());
  std::vector<int> binding(leaves.size());
#endif
  size_t i = 0;
  for (size_t n = 0; n < size; ++n) {
#ifndef PSPARQL_TRACE_BINDINGS
    if (!edge_run::footprints && edge_run::unpack_ids(packet.at(i)).second >= 0) {
      i += 1 + schema.slices.size() / 2;
      pivot_match::sum(total, 1);
      continue;
    }
#endif
    int center = read_row(packet, i, schema.slices.size(), row);
    pivot_match::sum(total, pivot_match::leaf_count(leaves, row.lists));
    if (edge_run::footprints) pivot_match::record(retained, center, schema, row.lists);
#ifdef PSPARQL_TRACE_BINDINGS
    if (!total.overflow) {
      for (size_t j = 0; j < leaves.size(); ++j) ordered[j] = row.lists[leaves[j]];
      local_star::trace(plan, center, ordered, binding, 0);
    }
#endif
  }
  if (i != packet.size()) throw std::logic_error("star batch row count mismatch");
  if (edge_run::footprints) edge_run::accumulate(retained);
}

// Each rank has fewer than cap rows left. Give the full tail groups to the
// largest remainders and the final partial group to the next largest. Each
// recipient holds its own rows up to its target and donors fill the deficits.
inline size_t pack_tails(std::vector<Word> &packet, const std::vector<size_t> &offsets, size_t cap) {
  const Word local = offsets.size() - 1;
  std::vector<Word> sizes(_num_workers);
  MPI_Allgather(&local, 1, MPI_UNSIGNED_LONG_LONG, sizes.data(), 1, MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD);
  const Word total = std::accumulate(sizes.begin(), sizes.end(), Word{0});
  if (!total) return 0;
  std::vector<int> owners(_num_workers);
  std::iota(owners.begin(), owners.end(), 0);
  std::stable_sort(owners.begin(), owners.end(), [&](int a, int b) { return sizes[a] > sizes[b]; });
  owners.resize(total / cap + (total % cap != 0));

  std::vector<Word> keep(_num_workers), ends;
  Word deficit = 0, target = 0;
  for (size_t g = 0; g < owners.size(); ++g) {
    int rank = owners[g];
    Word capacity = std::min<Word>(cap, total - g * cap);
    keep[rank] = std::min(sizes[rank], capacity);
    deficit += capacity - keep[rank];
    ends.push_back(deficit);
    if (rank == _my_rank) target = capacity;
  }
  if (!deficit) return target;

  Word position = 0;
  for (int r = 0; r < _my_rank; ++r) position += sizes[r] - keep[r];
  size_t row = keep[_my_rank];
  edge_run::Packets outgoing(_num_workers);
  for (size_t g = 0; g < ends.size() && row < local; ++g) {
    if (position >= ends[g]) continue;
    size_t count = std::min<Word>(local - row, ends[g] - position);
    auto &out = outgoing[owners[g]];
    out.insert(out.end(), packet.begin() + offsets[row], packet.begin() + offsets[row + count]);
    row += count;
    position += count;
  }
  packet.resize(offsets[keep[_my_rank]]);
  for (const auto &part : edge_run::exchange(outgoing, edge_run::RouteBytes))
    packet.insert(packet.end(), part.begin(), part.end());
  return target;
}

inline Word evaluate(const local_star::Plan &plan, const std::vector<GMatchVertex *> &candidates,
                     size_t cap, bool unique_input = false) {
  if (!cap) throw std::invalid_argument("star group capacity must be positive");
  pivot_match::Schema schema;
  schema.fixed = plan.fixed;
  for (const auto &leaf : plan.leaves) schema.slices.emplace_back(leaf.d, leaf.el);
  schema.finish();
  std::vector<int> leaves;
  for (const auto &leaf : plan.leaves) leaves.push_back(schema.slot(leaf));

  const bool deduplicate = !unique_input && !local_star::ordered_centers(candidates);
  std::unordered_set<int> assigned;
  std::vector<Word> packet;
  std::vector<size_t> offsets{0};
  pivot_match::Projection projected;
  projected.valid = true;
  pivot_match::Count total;
  for (const auto *v : candidates) {
    if (deduplicate && (!v || !assigned.insert(v->id).second)) continue;
    if (plan.center >= 0 && v->id != plan.center) continue;
    if (!pivot_match::project(*v, schema, projected.lists)) continue;
    write_row(v->id, projected, packet);
    offsets.push_back(packet.size());
    if (offsets.size() - 1 == cap) {
      count_group(plan, schema, leaves, packet, cap, total);
      packet.clear();
      offsets.resize(1);
    }
  }
  size_t tail = offsets.size() - 1;
  if (_num_workers > 1 && cap > 1) tail = pack_tails(packet, offsets, cap);
  count_group(plan, schema, leaves, packet, tail, total);
  edge_run::flush();
  if (total.overflow) throw std::overflow_error("star result count exceeds unsigned long long");
  return total.value;
}
} // namespace packed_star
