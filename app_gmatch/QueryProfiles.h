#pragma once
#include "GMatchSubgraph.h"
#include "YagoPlan.h"
#include "util/query_stats.h"
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <unistd.h>

namespace query_profiles {
enum Rule { General, Predicate, Constant, Subject, Object, Reciprocal };
inline bool has_anchor(Rule rule) { return rule == Subject || rule == Object || rule == Reciprocal; }
struct Policy {
  Rule rule = General;
  int mode = edge_run::Auto;
  int batch = 4096;
  int predicate = 0;
  int hit = 0; // 0 general, 1 calibrated on this scale, 2 family default
};
static bool enabled = false;
static std::string key, file;
static unsigned long long input_triples = 0;
static unsigned long long retained_input_triples = 0;
static std::map<int, unsigned long long> query_predicates;
constexpr unsigned long long small_anchor = 64;

// Collect input counts before the worker broadcasts its legacy frequency
// tables.
template <class Graphs, class Frequencies>
void collect(const Graphs &graphs, const Frequencies &local, const unsigned long long *raw = nullptr) {
  if (!enabled && !edge_run::is_direct(edge_run::mode))
    return;
  query_predicates.clear();
  for (const auto &graph : graphs)
    for (auto *v : graph)
      for (const auto &e : v->value.adj)
        query_predicates.emplace(e.el, 0);
  std::vector<unsigned long long> counts(2 + query_predicates.size(), 0);
  for (const auto &e : local)
    counts[0] += e.second;
  counts[1] = raw ? *raw : counts[0];
  size_t i = 2;
  for (const auto &p : query_predicates) {
    auto found = local.find(p.first);
    if (found != local.end())
      counts[i] = found->second;
    ++i;
  }
  MPI_Allreduce(MPI_IN_PLACE, counts.data(), counts.size(),
                MPI_UNSIGNED_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
  retained_input_triples = counts[0];
  input_triples = counts[1]; // Registry scale refers to the complete input.
  i = 2;
  for (auto &p : query_predicates)
    p.second = counts[i++];
}

inline std::string profile_name(const std::string &path) {
  auto name = path.substr(path.find_last_of("/\\") + 1);
  for (char &c : name)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (name.size() < 5 || name.substr(name.size() - 4) != ".TXT")
    return {};
  name.resize(name.size() - 4);
  if (name.compare(0, 6, "YAGO2_") == 0)
    name.erase(4, 1);
  for (const std::string &family : {std::string("LUBM"), std::string("YAGO")}) {
    const std::string prefix = family + "_Q";
    int last = family == "LUBM" ? 7 : 4;
    if (name.size() == prefix.size() + 1 &&
        name.compare(0, prefix.size(), prefix) == 0 && name.back() >= '1' &&
        name.back() < '1' + last)
      return name;
  }
  return {};
}

inline void start(const char *exe, const char *query_path) {
  enabled = true;
  key = profile_name(query_path);
  if (const char *override_file = std::getenv("PSPARQL_QUERY_PROFILES"))
    file = override_file;
  else {
    char text[4096];
    auto n = readlink("/proc/self/exe", text, sizeof(text));
    file = (n > 0 && n < static_cast<ssize_t>(sizeof(text)))
               ? std::string(text, n)
               : std::string(exe);
    file += ".profiles";
  }
}

// Canonical directed triples in the active RDF dictionary. Negative IDs are
// query variables; renaming them or changing row order leaves this key intact.
inline std::string signature(const std::vector<GMatchVertex *> &graph) {
  using Triple = std::array<int, 3>;
  std::vector<Triple> facts;
  std::map<int, int> slots;
  for (auto *v : graph) {
    if (v->id < 0)
      slots.emplace(v->id, 0);
    for (const auto &e : v->value.adj)
      if (e.d == EdgeDirect::OUT)
        facts.push_back({v->id, e.el, e.id});
  }
  if (slots.size() > 6 || facts.size() > 12)
    return {};
  int next = 0;
  for (auto &it : slots)
    it.second = next++;
  std::vector<int> variables;
  for (int i = next; i > 0; --i)
    variables.push_back(-i);
  std::vector<Triple> best;
  do {
    auto renamed = facts;
    for (auto &f : renamed) {
      for (int pos : {0, 2})
        if (f[pos] < 0)
          f[pos] = variables.at(slots.at(f[pos]));
    }
    std::sort(renamed.begin(), renamed.end());
    if (best.empty() || renamed < best)
      best.swap(renamed);
  } while (std::next_permutation(variables.begin(), variables.end()));
  std::ostringstream stream;
  for (const auto &f : best)
    stream << f[0] << ',' << f[1] << ',' << f[2] << '/';
  return stream.str();
}

// Portable role descriptions allow a named query to keep its strategy after
// RDF dictionary IDs or the input size change. All matches still use the actual
// graph.
struct Shape {
  std::string topology;
  std::map<int, std::string> predicates;
  std::map<int, int> occurrences;
};
inline Shape describe(const std::vector<GMatchVertex *> &graph) {
  std::map<int, std::array<int, 4>> degrees;
  for (auto *v : graph)
    for (const auto &e : v->value.adj)
      if (e.d == EdgeDirect::OUT) {
        ++degrees[v->id][2 + (e.id >= 0)];
        ++degrees[e.id][v->id >= 0];
      }
  std::map<int, std::string> nodes;
  for (const auto &item : degrees) {
    std::ostringstream text;
    text << (item.first < 0 ? 'v' : 'c');
    for (int n : item.second)
      text << '.' << n;
    nodes[item.first] = text.str();
  }
  std::map<int, std::vector<std::string>> arcs;
  for (auto *v : graph)
    for (const auto &e : v->value.adj)
      if (e.d == EdgeDirect::OUT) {
        arcs[e.el].push_back(nodes[v->id] + ">" + nodes[e.id] +
                             (e.id == v->id ? "@" : ""));
      }
  Shape shape;
  std::vector<std::string> groups;
  for (auto &item : arcs) {
    std::sort(item.second.begin(), item.second.end());
    std::string group;
    for (const auto &arc : item.second)
      group += arc + "+";
    shape.predicates[item.first] = group;
    shape.occurrences[item.first] = item.second.size();
    groups.push_back(group);
  }
  std::sort(groups.begin(), groups.end());
  for (const auto &group : groups)
    shape.topology += group + "/";
  return shape;
}

struct Preview {
  bool registered = false, may_use_yago = false;
  std::set<int> modes;
};

inline Policy lookup(const std::vector<GMatchVertex *> &graph,
                     unsigned long long triples, Preview *preview = nullptr,
                     bool *exact_signature = nullptr) {
  if (preview) *preview = {};
  if (exact_signature) *exact_signature = false;
  if (key.empty())
    return {};
  std::ifstream input(file);
  if (!input)
    return {};
  const auto pattern = signature(graph);
  if (pattern.empty())
    return {};
  static const std::map<std::string, Rule> rules = {{"predicate", Predicate},
                                                    {"constant", Constant},
                                                    {"subject", Subject},
                                                    {"object", Object}, {"reciprocal", Reciprocal}};
  auto shape = describe(graph);
  Policy family;
  bool have_layout = false;
  std::pair<bool, unsigned long long> nearest{true, ~0ULL};
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string name, rule, mode, registered;
    unsigned long long scale;
    int batch, predicate;
    if (!(fields >> name >> scale >> rule >> mode >> batch >> predicate >>
          registered) ||
        name != key || !rules.count(rule) || batch < 1 || batch > 4096)
      continue;
    std::string topology, marked;
    fields >> topology >> marked;
    int ranks = 0, threads = 0;
    fields >> ranks >> threads;
    const bool same_layout = ranks == _num_workers && threads == num_compers;
    const bool calibrated = same_layout && scale == triples && registered == pattern;
    if (registered != pattern && topology != shape.topology)
      continue;
    int m = 0;
    while (m < edge_run::ModeCount && mode != edge_run::mode_names[m])
      ++m;
    if (m == edge_run::ModeCount)
      continue;
    Rule anchor_rule = rules.at(rule);
    if (anchor_rule == Reciprocal) {
      yago_match::Plan q4;
      if (!yago_match::identify(graph, q4) || !q4.reciprocal) continue;
      if (registered == pattern ? predicate != q4.link : shape.predicates.at(q4.link) != marked) continue;
      predicate = q4.link;
    } else if (anchor_rule == Subject || anchor_rule == Object) {
      if (registered != pattern) {
        // Resolve the old predicate ID from its actual role in the new
        // encoding. For structurally interchangeable edges, prefer the rarer
        // predicate.
        std::pair<unsigned long long, int> best{~0ULL, 0};
        for (const auto &item : shape.predicates) {
          if (item.second == marked && shape.occurrences.at(item.first) == 1)
            best = std::min(best, std::make_pair(preview ? 0ULL : query_predicates.at(item.first),
                                                 item.first));
        }
        if (best.first == ~0ULL) continue;
        predicate = best.second;
      }
      auto count = shape.occurrences.find(predicate);
      if (count == shape.occurrences.end() || count->second != 1)
        continue;
    }
    if (exact_signature && registered == pattern) *exact_signature = true;
    if (preview) {
      // During input loading the triple count is still unknown. Keep the
      // sparse index if a selectable scale on the preferred layout uses it.
      preview->registered = true;
      if (same_layout && !have_layout) {
        have_layout = true;
        preview->may_use_yago = false;
        preview->modes.clear();
      }
      if (same_layout || !have_layout) {
        preview->may_use_yago |= edge_run::is_yago(static_cast<edge_run::Mode>(m));
        preview->modes.insert(m);
      }
      continue;
    }
    Policy p;
    p.rule = anchor_rule;
    p.mode = m;
    p.batch = batch;
    p.predicate = predicate;
    p.hit = calibrated ? 1 : 2;
    if (calibrated)
      return p;
    const auto distance = std::make_pair(!same_layout, scale > triples ? scale - triples : triples - scale);
    if (distance < nearest) {
      nearest = distance;
      family = p;
    }
  }
  return family;
}

inline Policy select(const std::vector<GMatchVertex *> &graph, bool single) {
  std::array<int, 5> data{};
  if (_my_rank == 0) {
    Policy p = single ? lookup(graph, input_triples) : Policy{};
    data = {static_cast<int>(p.rule), p.mode, p.batch, p.predicate, p.hit};
  }
  MPI_Bcast(data.data(), data.size(), MPI_INT, 0, MPI_COMM_WORLD);
  Policy p;
  p.rule = static_cast<Rule>(data[0]);
  p.mode = data[1];
  p.batch = data[2];
  p.predicate = data[3];
  p.hit = data[4];
  edge_run::mode =
      single ? static_cast<edge_run::Mode>(p.mode) : edge_run::Root;
  edge_run::batch = p.batch;
  return p;
}

struct FixedAnchor {
  bool found = false;
  int predicate = 0;
  EdgeDirect direction = EdgeDirect::OUT;
  unsigned long long degree = 0;
};

template <class Table, class Local, class Frequency>
FixedAnchor choose_anchor(const Policy &p, const std::vector<GMatchVertex *> &graph,
                   Table &query, const Local &local, const Frequency &frequency,
                   bool single, GMatchVertex *&first, GMatchVertex *&second) {
  if (has_anchor(p.rule)) {
    for (auto *v : graph)
      for (const auto &e : v->value.adj)
        if (e.d == EdgeDirect::OUT && e.el == p.predicate &&
            (p.rule != Reciprocal || v->id < e.id)) {
          first = v;
          second = query.find(e.id)->second;
          if (p.rule == Object)
            std::swap(first, second);
        }
  }
  if (p.rule == General && single) {
    // Use the best global predicate as the initial estimate, then compare it
    // with actual directional degrees at the query constants on their owners.
    std::vector<std::tuple<int, int, int, int>> directions;
    for (auto *v : graph)
      if (v->value.l >= 0)
        for (const auto &e : v->value.adj)
          directions.emplace_back(v->id, e.id, e.el, static_cast<int>(e.d));
    std::sort(directions.begin(), directions.end());
    std::vector<unsigned long long> degrees(directions.size());
    for (size_t i = 0; i < directions.size(); ++i) {
      int src, dst, pred, dir;
      std::tie(src, dst, pred, dir) = directions[i];
      auto role = query.find(src)->second, neighbor = query.find(dst)->second;
      auto found = local.find(role->value.l);
      if (found == local.end())
        continue;
      for (const auto &e : found->second->value.adj)
        if (e.el == pred && static_cast<int>(e.d) == dir &&
            (neighbor->value.l < 0 || neighbor->value.l == e.l) &&
            (src != dst || e.id == found->second->id))
          ++degrees[i];
    }
    if (!degrees.empty())
      MPI_Allreduce(MPI_IN_PLACE, degrees.data(), degrees.size(),
                    MPI_UNSIGNED_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
    unsigned long long best = ~0ULL;
    for (const auto &e : first->value.adj)
      if (e.id == second->id) {
        auto it = frequency.find(e.el);
        best =
            std::min(best, it == frequency.end()
                               ? 0ULL
                               : static_cast<unsigned long long>(it->second));
      }
    size_t winner = directions.size();
    for (size_t i = 0; i < directions.size(); ++i)
      if (degrees[i] < best ||
          (degrees[i] == best && winner == directions.size())) {
        winner = i;
        best = degrees[i];
      }
    if (winner != directions.size()) {
      first = query.find(std::get<0>(directions[winner]))->second;
      second = query.find(std::get<1>(directions[winner]))->second;
      if (best <= small_anchor)
        edge_run::mode = edge_run::Endpoint;
      FixedAnchor anchor;
      anchor.found = true;
      anchor.predicate = std::get<2>(directions[winner]);
      anchor.direction = static_cast<EdgeDirect>(std::get<3>(directions[winner]));
      anchor.degree = best;
      return anchor;
    }
  }
  return {};
}

inline void report(const Policy &p, const GMatchVertex &first, const GMatchVertex &second) {
  if (_my_rank == 0)
    std::fprintf(
        stderr,
        "QUERY_PROFILE %s mode=%s batch=%d first=%d second=%d ranks=%d threads=%d source=%s\n",
        p.hit ? key.c_str() : "general", edge_run::selected_empty ? "empty" : edge_run::mode_names[edge_run::mode],
        edge_run::batch, first.id, second.id, _num_workers, num_compers,
        p.hit == 1   ? "calibrated"
        : p.hit == 2 ? "family"
                     : "general");
}
} // namespace query_profiles
