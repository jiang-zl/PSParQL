#ifndef GMATCHWORKER_H_
#define GMATCHWORKER_H_

#include "subg-dev.h"
#include "GMatchComper.h"
#include "EdgeRouting.h"
#include "QueryProfiles.h"
#include "GroupingControl.h"
#include "LocalStar.h"
#include "QueryDomain.h"
#include "PivotMatch.h"
#include "PackedStar.h"
#include "YagoCount.h"
#include "YagoQ4Input.h"
#include "GeneralQuery.h"
#include <limits>
#include <unordered_set>

class GMatchWorker : public Worker<GMatchComper>
{
  yago_match::Plan yago;
  bool yago_shape = false;
  bool q4_predicates = false;
  std::unique_ptr<yago_match::Q4Input> reciprocal_input;
  std::unordered_set<int> first_starts, second_starts;
  general_query::InputFilter general_filter;
  local_star::Plan star;
  pivot_match::Plan pivot;
  bool general_direct = false;
  const query_domain::PredicateIndex *resident_index = nullptr;
  int profile_hit = 0;

  void prepare_start_index() override {
    if (query_vertexes.size() != 1) return;
    if (query_profiles::enabled) {
      int options[2]{};
      if (!query_profiles::key.empty()) {
        if (_my_rank == MASTER_RANK) {
          query_profiles::Preview preview;
          query_profiles::lookup(query_vertexes.front(), 0, &preview);
          options[0] = preview.registered;
          options[1] = preview.may_use_yago;
        }
        MPI_Bcast(options, 2, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
      }
      if (!options[0]) filter_input_edges = general_filter.compile(query_vertexes.front());
      if (!options[1]) return;
    } else if (!edge_run::is_yago(edge_run::mode)) return;
    yago_shape = yago_match::compile(query_vertexes.front(), yago);
    if (!yago_shape) return;
    if (!query_profiles::enabled && !yago_match::accepts(yago, edge_run::mode)) return;
    collect_start_ids = edge_run::control_mode < 0;
    if (yago.kind == yago_match::Kind::Q4) {
      filter_input_edges = q4_predicates = true;
      if (yago.reciprocal) {
        defer_input_rows = true;
        reciprocal_input.reset(new yago_match::Q4Input);
      }
      if (_my_rank == MASTER_RANK)
        std::fprintf(stderr, "Q4_INPUT_PLAN variant=%s marriage=%d birthplace=%d name=%d\n",
                     yago.reciprocal ? "reciprocal" : "directed", yago.link, yago.birth, yago.name);
    }
    start_predicate = yago.link;
    second_start_predicate = yago.kind == yago_match::Kind::Q2 ? yago.other_link : yago.link;
  }

  bool keep_input_edge(Label subject, const AdjItem &edge, bool self) const override {
    if (q4_predicates) return edge.el == yago.link || edge.el == yago.birth || edge.el == yago.name;
    return general_filter.accepts(subject, edge, self);
  }

  void stage_input_edge(VertexID subject, Label label, const AdjItem &edge) override {
    reciprocal_input->add(yago, subject, label, edge);
  }

  void finish_staged_input() override {
    VTable rows;
    reciprocal_input->finish(yago, [&](int id, Label label, const AdjItem &edge) {
      append_input_edge(rows, input_row(rows, id, label), edge);
      if (collect_start_ids && edge.el == yago.link) first_starts.insert(id);
    });
    append_input_rows(rows, vertexes);
  }

  void choose_general_operator(const VertexVec &graph, const GMatchVertex &first, const GMatchVertex &second,
                               const query_profiles::FixedAnchor &anchor) {
    if ((!filter_input_edges && !resident_index) || edge_run::control_mode >= 0) return;
    for (const auto &p : query_profiles::query_predicates) {
      if (!p.second) { edge_run::selected_empty = true; return; }
    }
    int dictionary = rdf_dictionary_ids;
    MPI_Allreduce(MPI_IN_PLACE, &dictionary, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (!dictionary) return;
    if (anchor.found && !anchor.degree) { edge_run::selected_empty = true; return; }
    if (binding_rows::current) return;
    if (local_star::compile(graph, star)) {
      edge_run::mode = edge_run::LocalStar;
      general_direct = true;
      return;
    }
    // Keep the selective starting edge. Of its two ends, prefer a variable
    // that can enforce more of the remaining constraints from its own row.
    const bool prefer_second = first.id >= 0 || (second.id < 0 && second.value.adj.size() > first.value.adj.size());
    const auto &preferred = prefer_second ? second : first;
    if (pivot_match::compile(graph, preferred.id, pivot, {first.id, second.id})) {
      // Independent branches can be counted where their center already
      // resides. When branches constrain one another, prune them before routing.
      const bool linked = std::any_of(pivot.components.begin(), pivot.components.end(),
                                      [](const pivot_match::Component &c) { return c.order.size() > 1; });
      edge_run::mode = linked ? edge_run::ReducedPivot : edge_run::Pivot;
      general_direct = true;
      return;
    }
    for (const auto &e : first.value.adj)
      if (e.id == second.id && query_profiles::query_predicates.at(e.el) <= query_profiles::small_anchor)
        edge_run::mode = edge_run::Endpoint;
  }

  void remember_start_edge(VertexID subject, EdgeLabel predicate, VertexID object) override {
    // An input file may contain only part of a term's adjacency. Route these
    // sparse lists to the final row owners after graph partitioning.
    if (predicate == start_predicate) first_starts.insert(subject);
    else second_starts.insert(subject);
    if (yago.kind == yago_match::Kind::Q4) second_starts.insert(object);
  }

  const std::vector<GMatchVertex *> &yago_candidates(std::vector<GMatchVertex *> &posting) {
    const bool second = yago.incoming || (yago.kind == yago_match::Kind::Q2 && yago.link != start_predicate);
    const auto &starts = second ? second_starts : first_starts;
    edge_run::Packets outgoing(_num_workers);
    for (int id : starts) outgoing[hash(id)].push_back(id);
    auto incoming = edge_run::exchange(outgoing, edge_run::RouteBytes);
    first_starts.clear();
    second_starts.clear();
    std::vector<int> ids;
    for (const auto &packet : incoming) ids.insert(ids.end(), packet.begin(), packet.end());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    posting.reserve(ids.size());
    for (int id : ids) {
      auto row = local_table.find(id);
      if (row == local_table.end()) throw std::logic_error("YAGO start reached incorrect owner");
      posting.push_back(row->second);
    }
    edge_run::add(edge_run::IndexItems, ids.size());
    return posting;
  }

  const VertexVec &direct_candidates(int center, VertexVec &posting) {
    if (edge_run::is_yago(edge_run::mode)) {
      if (resident_index)
        return resident_index->get(yago.incoming ? EdgeDirect::IN : EdgeDirect::OUT, yago.link);
      if (collect_start_ids) return yago_candidates(posting);
    }
    return query_domain::candidates(*query_graph_table.find(center)->second, local_table, vertexes, posting);
  }

public:
  GMatchWorker(int num_compers) : Worker<GMatchComper>(num_compers) {}
  GMatchWorker(int threads, GraphPartition &data, const std::string &scratch)
      : Worker<GMatchComper>(threads, scratch, scratch, &data) {}

  bool prepare_resident_query(const std::vector<std::array<int, 3>> &triples,
                              const std::string &key, const query_domain::PredicateIndex &index) {
    resident_index = &index;
    query_vertexes.emplace_back();
    auto &query = query_vertexes.back();
    for (const auto &triple : triples) if (triple[1] < 0) return false;
    for (const auto &triple : triples) {
      const int subject = triple[0], object = triple[2];
      append_input_edge(query_graph_table, input_row(query_graph_table, subject, subject),
                        {object, object, EdgeDirect::OUT, triple[1]});
    }
    std::vector<int> fixed, exists;
    for (const auto &entry : query_graph_table) {
      auto *v = entry.second;
      finalize_adjacency(*v);
      query.push_back(v);
      query_vertex_label.insert(v->value.l);
      if (v->id >= 0) {
        fixed.push_back(v->id);
        exists.push_back(local_table.count(v->id));
      }
    }
    if (!general_filter.compile(query)) return false;
    if (!fixed.empty()) {
      MPI_Allreduce(MPI_IN_PLACE, exists.data(), exists.size(), MPI_INT, MPI_MAX, MPI_COMM_WORLD);
      for (size_t i = 0; i < fixed.size(); ++i)
        if (exists[i]) data_vertex_label_frequency[fixed[i]] = 1;
    }
    query_profiles::collect(query_vertexes, data_edge_label_frequency);
    query_profiles::key = key == "-" ? "" : key;
    if (key == "LUBM") {
      // The controller recognizes the ontology. Let the actual registry
      // resolve its query topology, including renumbered RDF dictionaries.
      int match = 0;
      if (_my_rank == MASTER_RANK) {
        std::vector<int> exact, compatible;
        for (int i = 1; i <= 7; ++i) {
          query_profiles::key = "LUBM_Q" + std::to_string(i);
          bool same = false;
          if (query_profiles::lookup(query, query_profiles::input_triples, nullptr, &same).hit) {
            compatible.push_back(i);
            if (same) exact.push_back(i);
          }
        }
        const auto &best = exact.empty() ? compatible : exact;
        if (best.size() == 1) match = best.front();
      }
      MPI_Bcast(&match, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
      query_profiles::key = match ? "LUBM_Q" + std::to_string(match) : "";
    }
    if (query_profiles::key.compare(0, 5, "YAGO_") == 0)
      yago_shape = yago_match::compile(query, yago);
    return true;
  }

  int selected_profile() const { return profile_hit; }

  int check_profile(const char *query_path) {
    int matched = 0;
    if (_my_rank == MASTER_RANK) {
      load_query_graph(query_path, query_vertexes);
      query_profiles::Preview preview;
      if (query_vertexes.size() == 1) query_profiles::lookup(query_vertexes.front(), 0, &preview);
      matched = preview.registered;
      std::ostringstream modes;
      for (int m : preview.modes) modes << (m == *preview.modes.begin() ? "" : ",") << edge_run::mode_names[m];
      std::fprintf(stderr, "QUERY_PROFILE_CHECK key=%s matched=%d modes=%s registry=%s readable=%d",
                   query_profiles::key.c_str(), matched, modes.str().c_str(), query_profiles::file.c_str(),
                   static_cast<int>(std::ifstream(query_profiles::file).good()));
      if (query_vertexes.size() == 1 && yago_match::identify(query_vertexes.front(), yago)
          && yago.kind == yago_match::Kind::Q4)
        std::fprintf(stderr, " variant=%s marriage=%d birthplace=%d name=%d",
                     yago.reciprocal ? "reciprocal" : "directed", yago.link, yago.birth, yago.name);
      std::fputc('\n', stderr);
    }
    MPI_Bcast(&matched, 1, MPI_INT, MASTER_RANK, MPI_COMM_WORLD);
    global_end_label = true;
    return matched ? 0 : 1;
  }

  void collect_query_statistics() override {
    query_profiles::collect(query_vertexes, data_edge_label_frequency, filter_input_edges ? &input_edges_read : nullptr);
    if (q4_predicates && edge_run::stats) {
      unsigned long long local = 0, total = 0;
      for (const auto *v : vertexes) local += v->value.outAdjSize;
      MPI_Reduce(&local, &total, 1, MPI_UNSIGNED_LONG_LONG, MPI_SUM, MASTER_RANK, MPI_COMM_WORLD);
      if (_my_rank == MASTER_RANK)
        std::printf("Q4_INPUT read=%llu predicate_records=%llu graph_triples=%llu pruning=%s\n",
                    query_profiles::input_triples, query_profiles::retained_input_triples, total,
                    reciprocal_input ? reciprocal_input->stage_name() : "predicates");
    } else if (filter_input_edges && edge_run::stats && _my_rank == MASTER_RANK)
      std::printf("GENERAL_INPUT read=%llu retained=%llu\n", query_profiles::input_triples,
                  query_profiles::retained_input_triples);
  }

  bool compute_direct(FinalT &result) override {
    const auto mode = edge_run::mode;
    if (edge_run::selected_empty) {
      result[plan_list_table.begin()->first] = 0;
      if (_my_rank == MASTER_RANK) std::puts("QUERY_EXECUTION mode=empty");
      return true;
    }
    if (!edge_run::is_direct(mode)) return false;
    if (query_vertexes.size() == 1 && plan_list_table.begin()->second.size() != query_vertexes.front().size()) {
      if (_my_rank == MASTER_RANK) std::fprintf(stderr, "Direct query execution requires a connected query graph\n");
      MPI_Abort(MPI_COMM_WORLD, 2);
    }
    int supported = query_vertexes.size() == 1 && rdf_dictionary_ids;
    if (supported && !general_direct) {
      if (edge_run::is_yago(mode)) {
        supported = yago_shape && yago_match::accepts(yago, mode);
        if (supported) {
          yago.late_names = mode == edge_run::YagoCityFirst;
          yago.incoming = yago.kind == yago_match::Kind::Q4 && !yago.reciprocal &&
                          plan_list_table.begin()->first == yago.other_center;
          yago.pair_once = mode == edge_run::YagoReciprocal;
          if (yago.kind == yago_match::Kind::Q2 &&
              query_profiles::query_predicates.at(yago.other_link) < query_profiles::query_predicates.at(yago.link))
            std::swap(yago.link, yago.other_link);
        }
      } else if (edge_run::is_pivot(mode)) {
        const auto &roles = edge_run::programs.at(plan_list_table.begin()->first).roles;
        const int preferred = roles.front().id >= 0 && roles.size() > 1 ? roles[1].id : roles.front().id;
        supported = pivot_match::compile(query_vertexes.front(), preferred, pivot);
      } else {
        supported = local_star::compile(query_vertexes.front(), star);
      }
    }
    MPI_Allreduce(MPI_IN_PLACE, &supported, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (!supported) {
      edge_run::mode = edge_run::Root;
      if (_my_rank == MASTER_RANK) std::fprintf(stderr, "QUERY_EXECUTION fallback=root\n");
      return false;
    }
    int center = edge_run::is_pivot(mode) ? pivot.center : star.center;
    if (edge_run::is_yago(mode)) center = yago.incoming ? yago.other_center : yago.center;
    std::vector<GMatchVertex *> posting;
    const auto &centers = direct_candidates(center, posting);
    std::array<unsigned long long, 2> partial{};
    try {
      if (edge_run::is_yago(mode))
        partial[0] = yago_match::evaluate(yago, centers, local_table, edge_run::batch);
      else if (edge_run::is_pivot(mode))
        partial[0] = pivot_match::evaluate(pivot, centers, local_table, edge_run::batch,
                                           mode == edge_run::ReducedPivot);
      else if (mode == edge_run::PackedStar)
        partial[0] = packed_star::evaluate(star, centers, edge_run::batch, true);
      else
        partial[0] = local_star::evaluate(star, centers, edge_run::batch, true);
    } catch (const std::overflow_error &) {
      partial[1] = 1;
    }
    std::vector<unsigned long long> parts(2 * _num_workers);
    MPI_Allgather(partial.data(), 2, MPI_UNSIGNED_LONG_LONG, parts.data(), 2, MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD);
    size_t total = 0;
    for (int rank = 0; rank < _num_workers; ++rank) {
      if (parts[2 * rank + 1] || parts[2 * rank] > std::numeric_limits<size_t>::max() - total) {
        edge_run::count_overflow = true;
        return true;
      }
      total += parts[2 * rank];
    }
    result[plan_list_table.begin()->first] = total;
    if (_my_rank == MASTER_RANK)
      std::printf("QUERY_EXECUTION mode=%s center=%d\n", edge_run::mode_names[mode], center);
    return true;
  }

  void prepare_seed_tasks() override
  {
    if (edge_run::mode == edge_run::Root) return;
    if (edge_run::mode == edge_run::Auto && (edge_run::programs.size() != 1 ||
        edge_run::programs.begin()->second.roles.size() <= (size_t)edge_run::programs.begin()->second.arity)) {
      edge_run::auto_root = true;
      edge_run::mode = edge_run::Root;
      return;
    }
    // Seed windows are routed before compers start. Use normal scheduler files
    // for excess batches so both thread scheduling and MPI stealing stay bounded.
    global_vertex_pos = local_table.size();
    auto &ready = *static_cast<conque_p<TaskT> *>(global_task_queue);
    int resident = 0, in_file = 0;
    unique_ptr<ifbinstream> spill;
    auto finish_file = [&] {
      spill->close();
      spill.reset();
      global_file_list.enqueue(string(fname));
      ++global_file_num;
      in_file = 0;
    };
    for (const auto &entry : edge_run::programs) {
      const int root = entry.first;
      const auto &program = entry.second;
      edge_run::EdgeRouter router(program, query_graph_table, local_table);
      bool routed = router.route(vertexes, [&](const vector<int> &ids) {
        unique_ptr<TaskT> task(new TaskT);
        task->context = 0;
        task->group_id = root;
        task->subG.max_step = program.roles.size();
        task->subG.query_vertexs.push_back(root);
        task->subG.edge_seeds = ids;
        set<int> needed;
        for (size_t i=0; i<ids.size(); i+=2)
          for (int r=0; r<program.arity; ++r)
            if (program.needs_row(r)) needed.insert(ids[i+r]);
        task->to_pull.assign(needed.begin(),needed.end());
        if (resident < 256) {
          ++resident;
          ready.enqueue(task.release());
        } else {
          if (!spill) { set_fname(); spill.reset(new ifbinstream(fname)); }
          *spill << *task;
          if (++in_file == TASK_BATCH_NUM) finish_file();
        }
      });
      if (!routed) {
        global_vertex_pos = 0;
        edge_run::auto_root = true;
        edge_run::mode = edge_run::Root;
        break;
      }
    }
    if (spill) finish_file();
    edge_run::flush();
  }

  /*

  */
  virtual VertexT *toVertex(char *line)
  {
    VertexT *v = new VertexT;
    char *pch;
    pch = strtok(line, " \t");
    v->id = atoi(pch);
    pch = strtok(NULL, " \t");
    v->value.l = atoi(pch); // 标签为 int 类型

    // v->value.l = *pch; // 标签为 char 类型
    // v->value.l = 'a'; // 全部为同一个标签，从而退化成无标签匹配
    vector<AdjItem> &nbs = v->value.adj;
    AdjItem temp;
    while ((pch = strtok(NULL, " ")) != NULL)
    {
      temp.id = atoi(pch);
      pch = strtok(NULL, " ");
      temp.l = atoi(pch); // 标签为 int 类型
      // temp.l = *pch; // 标签为 char 类型
      // temp.l = 'a'; // 全部为同一个标签，从而退化成无标签匹配
      nbs.push_back(temp);
    }

    sort(nbs.begin(), nbs.end(), adj_comp);

    return v;
  }

  virtual void task_spawn(VertexT *v, vector<GMatchTask> &tcollector)
  {
    const hash_map<VertexID, QueryPlanVertexVec> &plan_order_map = *(hash_map<VertexID, QueryPlanVertexVec> *)global_query_plan_vertex_order;
    const hash_map<VertexID, VertexT *> &query_graph_table = *(hash_map<VertexID, VertexT *> *)global_query_graph_table;                             // 查询图顶点表
    const hash_map<VertexID, QueryPlanVertex> &query_plan_vertex_table = *(hash_map<VertexID, QueryPlanVertex> *)global_query_plan_vertex_table;     // 查询计划点表
    const hash_map<Label, vector<QueryGroup *>> &label_query_graph_group = *(hash_map<Label, vector<QueryGroup *>> *)global_label_query_graph_group; // 查询图分组，key：查询组的标签，value：对应标签的查询组，用于加速任务的生成

    for (const QueryGroup *group : seed_groups(label_query_graph_group, v->value.l))
    {
      const auto &query_vertexs = group->query_vertexs;
      hash_set<VertexID> query_graph_id_set; // 当前数据点 v 能够匹配到的查询图根顶点 id
      int max_step = 0;
      // 遍历查询组内所有的查询图，逐个判断是否可以生成 task
      for (const auto &qv : query_vertexs)
      {
        VertexT &root = *(query_graph_table.find(qv)->second);
        if (nlf_filter(v, root))
        {
          query_graph_id_set.insert(root.id);
          max_step = std::max(max_step, (int)plan_order_map.find(root.id)->second.size());
        }
      }

      if (query_graph_id_set.empty())
        continue; // 当前组的查询图不能生成任务

      // 为当前组生成 task
      GMatchTask t;
      t.subG.roots.push_back(*v);
      t.subG.query_vertexs.insert(t.subG.query_vertexs.end(), query_graph_id_set.begin(), query_graph_id_set.end());
      t.subG.max_step = max_step;
      addNode(t.subG, *v);
      t.context = 1;
      t.group_id = group->group_id;

      hash_set<VertexID> next;
      for (VertexID root : query_graph_id_set)
        expand_vertex(t.subG, *v, query_plan_vertex_table.find(root)->second,
                      query_plan_vertex_table, next);
      for (VertexID id : next)
        t.pull(id);
      tcollector.push_back(t);
    }
  }

  /**
   * 将邻接表 adj 与顶点列表 vec 进行交集运算
   *
   * @param adj       邻接表数据
   * @param vec       顶点列表
   * @param result    邻接表数据与 vec 的交集结果，输出参数
   */
  void intersect_vertex(const vector<AdjItem> &adj, const vector<VertexT> &vec, vector<AdjItem> &result)
  {
    for (const auto &v : vec)
    {
      // 邻接表与 vec 作交集
      for (const auto &nb : adj)
      {
        if (nb.id == v.id)
        {
          result.push_back(nb);
        }
      }
    }
  }

  // 为每个查询图的每个查询点生成该点的查询计划
  void addPlan_list(QueryPlanVertex &v, hash_map<VertexID, int> &Id_map_index, hash_set<Label> &matchLable,
                    hash_map<Label, vector<VertexID>> &matchLable_list, vector<query_judge> &query_combine_tag,
                    QueryPlanVertexVecList &plan_list)
  {
    query_judge query_x;
    query_x.id = v.id;
    // 查找每个查询点的父节点
    vector<AdjItem> v_parents = v.parent;
    vector<AdjItem> v_partner = v.partner;
    vector<int> parent_indext;
    for (int k = 0; k < v_parents.size(); k++)
    {
      // 如果
      if (Id_map_index.find(v_parents[k].id) != Id_map_index.end())
      {
        query_x.parents_indext.push_back(Id_map_index[v_parents[k].id]);
        query_x.bound_edges.push_back({Id_map_index[v_parents[k].id], reverse_direction(v_parents[k].d), v_parents[k].el});
        parent_indext.push_back(Id_map_index[v_parents[k].id]);
      }
    }
    for (int k = 0; k < v_partner.size(); k++)
    {
      if (Id_map_index.find(v_partner[k].id) != Id_map_index.end())
      {
        query_x.parents_indext.push_back(Id_map_index[v_partner[k].id]);
        query_x.bound_edges.push_back({Id_map_index[v_partner[k].id], reverse_direction(v_partner[k].d), v_partner[k].el});
        query_x.notree_indext.push_back(Id_map_index[v_partner[k].id]);
      }
    }

    // 每个查询点的祖先节点
    //  for(int k =0 ;k<query_x.parents_indext.size(); k++){
    //      int p_indext = query_x.parents_indext[k];
    //      vector<int> an_indext = query_combine_tag[p_indext].ancestor_indext;
    //      vector<VertexID> an_ids = query_combine_tag[p_indext].ancestor_ids;
    //      if(an_indext.size()!=0){
    //          query_x.ancestor_indext = an_indext;
    //          query_x.ancestor_ids = an_ids;
    //      }
    //      query_x.ancestor_indext.push_back(p_indext);
    //      query_x.ancestor_ids.push_back(plan_list[p_indext].id);
    //  }

    // query_x.ancestor_ids.push_back(v.id);

    // 输出父节点下标
    //  cout << "父节点下标： " ;
    //  for(int k= 0;k<query_x.parents_indext.size();k++){
    //      cout << query_x.parents_indext[k] << "  ";
    //  }
    //  cout << endl;

    // cout << "非树边： " ;
    // for(int k= 0;k<query_x.notree_indext.size();k++){
    //     cout << query_x.notree_indext[k]<<"  ";
    // }
    // cout << endl;

    // 输出祖先节点下标
    // cout << "祖先下标： " ;
    // for(int k= 0;k<query_x.ancestor_indext.size();k++){
    //     cout << query_x.ancestor_indext[k]<<"  ";
    // }
    // cout << endl;

    // //输出祖先节点id
    // cout << "祖先ID： " ;
    // for(int k= 0;k<query_x.ancestor_ids.size();k++){
    //     cout << query_x.ancestor_ids[k]<<"  ";
    // }
    // cout << endl;

    // 计算该点的下标，并将该下标保存在与id的映射中
    int v_index = plan_list.size();
    Id_map_index[v.id] = v_index;
    // cout << "该点的下标是： " << v_index << endl;

    // 判断该查询点的标签是否在前面出现过，如果出现则将该位置设置为ture，否则设置为false
    // 与该位置标签相同的点记录其下标,并输出
    if (matchLable.find(v.l) != matchLable.end())
    {
      // cout << "该点与排序前的有相同标签" <<endl;
      query_x.reLabel = true;
      vector<VertexID> label_list = matchLable_list.find(v.l)->second;
      // cout << "相同节点下标： ";
      for (int k = 0; k < label_list.size(); k++)
      {
        query_x.reLabel_indext.push_back(Id_map_index[label_list[k]]);
        // cout << query_x.reLabel_indext[k];
      }
      // cout << endl;
    }
    else
    {
      // cout << "该点与排序前的没有相同标签" <<endl;
      query_x.reLabel = false;
      matchLable.insert(v.l);
    }
    matchLable_list[v.l].push_back(v.id);

    // 将查询点的信息放入 query_combine_tag
    query_combine_tag.push_back(query_x);
    plan_list.push_back(v);
  }

  // 存在公共部分的最后一个点特殊处理
  void MatchingQueryPlancomm(QueryPlanVertexVecList order, hash_map<VertexID, vector<query_judge>> &combine_tag_table,
                             VertexID indextID)
  {
    // cout << "查询顶点为" << order[0].id <<"查询计划"<<endl;
    // QueryPlanVertexVecList order = it->second;
    vector<query_judge> query_combine_tag; // 该查询点的查询信息
    hash_map<VertexID, int> Id_map_index;  // 记录每个查询点对应的下标
    hash_set<Label> matchLable;            // 记录查询点的标签种类
    hash_map<Label, vector<VertexID>> matchLable_list;
    QueryPlanVertexVecList plan_list;
    for (int j = 0; j < order.size(); j++)
    {
      QueryPlanVertex v = order[j];
      // cout << "v点id: " << v.id << " ---  v点标签L： " << v.l <<endl;
      addPlan_list(v, Id_map_index, matchLable, matchLable_list, query_combine_tag, plan_list);
    }
    if (order[order.size() - 2].child.size() == 1 && order[order.size() - 1].parent.size() == 1 && !query_combine_tag[order.size() - 1].reLabel)
    {
      query_combine_tag[order.size() - 2].tag_last = true;
    }
    combine_tag_table[indextID] = query_combine_tag;
  }

  // 利用公共部分回溯的时候需要检查的信息
  void comm_check_information(hash_map<KeyT, QueryGroup *> &query_graph_group, hash_map<VertexID, vector<query_judge>> &comm_combine_tag_table,
                              hash_map<VertexID, vector<query_judge>> &combine_tag_table, hash_map<VertexID, QueryPlanVertexVecList> &q,
                              hash_map<int, vector<QueryPlanVertex>> &comm_query_plan_map)
  {
    for (const auto &group : query_graph_group)
    {
      vector<VertexID> &query_vertexs = group.second->query_vertexs; // 当前查询组包含的查询图
      if (query_vertexs.size() > 1)
      {
        vector<query_judge> &comm_query = comm_combine_tag_table[group.first];
        vector<QueryPlanVertex> &comm_order = comm_query_plan_map[group.first];
        for (VertexID queryID : query_vertexs)
        {
          // cout<<"查询图id---queryID:"<<queryID<<endl;

          vector<query_judge> &query = combine_tag_table[queryID];

          QueryPlanVertexVecList &order = q[queryID];
          // cout << "8888"<<endl;
          hash_set<int> reindext;
          // 根节点是否需要检查
          //  cout <<comm_order[0].child.size()<<endl;
          //  cout << order[0].child.size()<<endl;
          if ((comm_order[0].child.size()) != (order[0].child.size()))
          {
            //  cout << "6666"<<endl;
            query[0].ifcheck_indext.push_back(0);
            //  cout << "7777"<<endl;
            reindext.insert(0);
          }
          //    cout << "9999"<<endl;
          for (int i = 1; i < comm_query.size(); i++)
          {
            // 利用公共结果继续回溯的时候需要检查的点的下标
            if ((comm_order[i].child.size()) != (order[i].child.size()))
            {
              if (reindext.find(i) == reindext.end())
              {
                query[0].ifcheck_indext.push_back(i);
                // cout<<"11111需要检查的点下标:"<<i<<endl;
                reindext.insert(i);
              }
            }
            // 单查询图与公共子图之间缺少的非树边
            vector<int> &notree_e = query[i].notree_indext;
            vector<int> &comm_notree_e = comm_query[i].notree_indext;
            if (notree_e.size() != comm_notree_e.size())
            {
              for (int j : notree_e)
              {
                bool flag = true;
                for (int m : comm_notree_e)
                {
                  if (j == m)
                  {
                    flag = false;
                    break;
                  }
                }
                if (flag)
                {
                  comm_notree eage;
                  eage.pointx = j;
                  eage.pointy = i;
                  query[0].notree_e.push_back(eage);
                  // cout<<"需要检查的非树边:( "<<j <<" , "<< i <<" )" <<endl;
                  if (reindext.find(j) == reindext.end())
                  {
                    // cout<<"需要检查的点下标:"<<j<<endl;
                    query[0].ifcheck_indext.push_back(j);
                    reindext.insert(j);
                  }
                  if (reindext.find(i) == reindext.end())
                  {
                    // cout<<"需要检查的点下标:"<<i<<endl;
                    query[0].ifcheck_indext.push_back(i);
                    reindext.insert(i);
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  // 没有公共部分的最后一个点特殊处理
  void MatchingQueryPlan(QueryPlanVertexVec &plan_order_list, QueryPlanVertexVecList &plan_list,
                         hash_map<VertexID, vector<query_judge>> &combine_tag_table, bool &query_last)
  {
    // 最后一层的顶点数量
    int lastSize = plan_order_list[plan_order_list.size() - 1].size();
    int lastPsize = plan_order_list[plan_order_list.size() - 1][0].parent.size();
    vector<query_judge> query_combine_tag; // 该查询点的查询信息
    hash_map<VertexID, int> Id_map_index;  // 记录每个查询点对应的下标
    hash_set<Label> matchLable;            // 记录查询点的标签种类
    hash_map<Label, vector<VertexID>> matchLable_list;
    bool tag_1 = false;

    // cout << "lastSize： " << lastSize << ":" <<"lastPsize: " << lastPsize <<endl;
    if (lastSize == 1 & lastPsize == 1)
    {
      // cout << "有最后的点" << endl;
      QueryPlanVertex childv = plan_order_list[plan_order_list.size() - 1][0]; // 最后一个点
      vector<AdjItem> parent = childv.parent;                                  // 最后一个点父节点
      VertexID parentID = parent[0].id;                                        // 最后一个点父节点id
      QueryPlanVertex parentv;                                                 // 保存最后一个节点
      for (int k = 0; k < plan_order_list.size(); k++)
      {
        if (k == plan_order_list.size() - 2)
        { // 进入倒数第二层
          for (int j = 0; j < plan_order_list[k].size(); j++)
          {
            if (plan_order_list[k][j].id != parentID)
            {
              addPlan_list(plan_order_list[k][j], Id_map_index, matchLable, matchLable_list, query_combine_tag, plan_list);
            }
            else
            {
              parentv = plan_order_list[k][j];
            }
          }
          addPlan_list(parentv, Id_map_index, matchLable, matchLable_list, query_combine_tag, plan_list);
        }
        else
        {
          for (int j = 0; j < plan_order_list[k].size(); j++)
          {
            addPlan_list(plan_order_list[k][j], Id_map_index, matchLable, matchLable_list, query_combine_tag, plan_list);
          }
        }
      }
      tag_1 = true; // 最后一个点可以特殊处理
      // query_last = true;
    }
    else
    {
      // cout << "没有最后的点" << endl;
      for (int k = 0; k < plan_order_list.size(); k++)
      {
        for (int j = 0; j < plan_order_list[k].size(); j++)
        {
          addPlan_list(plan_order_list[k][j], Id_map_index, matchLable, matchLable_list, query_combine_tag, plan_list);
        }
      }
      // query_last=false;
    }
    // 将查询计划放入combine_tag_table
    if (tag_1 & !query_combine_tag[plan_list.size() - 1].reLabel)
    {
      query_combine_tag[plan_list.size() - 2].tag_last = true;
    }
    combine_tag_table[plan_order_list[0][0].id] = query_combine_tag;
  }
/**
 * 检测查询组内查询图的公共子图部分
 *
 * @param query_graph_group   查询组
 */
#ifndef ENABLE_SPARQL
  virtual void detect_common_subgraph(hash_map<KeyT, QueryGroup *> &query_graph_group)
  {
    // cout << "进入detect_common_subgraph" <<endl;
    hash_map<VertexID, vector<query_judge>> &combine_tag_table = *(hash_map<VertexID, vector<query_judge>> *)global_query_combine_tag;
    hash_map<VertexID, vector<query_judge>> &comm_combine_tag_table = *(hash_map<VertexID, vector<query_judge>> *)global_comm_combine_tag_table;
    hash_map<VertexID, VertexT *> &query_graph_table = *(hash_map<VertexID, VertexT *> *)global_query_graph_table; // 查询图顶点表
    hash_map<VertexID, vector<int>> &ifhasChild = *(hash_map<VertexID, vector<int>> *)global_ishasChild;
    hash_map<VertexID, QueryPlanVertexVec> &plan_order_map = *(hash_map<VertexID, QueryPlanVertexVec> *)global_query_plan_vertex_order;
    hash_map<VertexID, QueryPlanVertexVecList> &q = *(hash_map<VertexID, QueryPlanVertexVecList> *)global_query_plan_vertex_order_list;
    hash_map<VertexID, QueryGroup *> &lsh_query_graph_group_table = *(hash_map<VertexID, QueryGroup *> *)global_lsh_query_graph_group_table; // 查询图分组表，key：查询图 id，value：查询组，用于记录每个查询图对应的分组
    hash_map<VertexID, EdgeVector> &edge_vec_table = *(hash_map<VertexID, EdgeVector> *)global_same_layer_edge;                              // 非树边表
    hash_map<int, vector<QueryPlanVertex>> comm_query_plan_map;                                                                              // 公共查询图的查询计划，key：查询组号，value：查询组对应的查询计划

    // 逐个查询组检测公共子结构
    for (const auto &group : query_graph_group)
    {
      vector<VertexID> &query_vertexs = group.second->query_vertexs; // 当前查询组包含的查询图
      if (query_vertexs.size() == 1)
      {
        continue;
      }

      // 检测公共子结构
      vector<AdjItem> common_adj; // 当前组查询图根顶点的的共同点（星状结构）
      vector<AdjItem> &adj1 = query_graph_table[query_vertexs[0]]->value.adj;
      hash_set<Label> labels_set; // 最终交集结果
      for (const auto &v : adj1)
        labels_set.insert(v.l);

      // 确定公共标签
      for (int i = 1; i < query_vertexs.size(); i++)
      {
        vector<AdjItem> &adj2 = query_graph_table[query_vertexs[i]]->value.adj;
        vector<Label> intersection_result; // 中间交集结果
        for (const auto &v : adj2)
        {
          if (labels_set.find(v.l) != labels_set.end())
          {
            intersection_result.push_back(v.l);
          }
        }
        labels_set.clear();
        labels_set.insert(intersection_result.begin(), intersection_result.end());
      }

      // 构建公共子结构
      vector<QueryPlanVertex> query_plan_vec(1 + labels_set.size()); // 存储公共查询点对应的查询计划点
      GMatchSubgraph &comm_subgraph = group.second->comm_subgraph;
      hash_map<VertexID, VertexID> &map_table = group.second->map_table;
      VertexID v_id = 1; // 公共子结构的查询点 id
      GMatchVertex temp_v;
      temp_v.id = v_id;
      temp_v.value.l = query_graph_table[query_vertexs[0]]->value.l;
      comm_subgraph.addVertex(temp_v);
      query_plan_vec[v_id - 1].id = temp_v.id;
      query_plan_vec[v_id - 1].l = temp_v.value.l;

      hash_map<Label, VertexID> id_tabel; // 公共子结构的 id 表
      for (const auto &item : labels_set)
      {
        id_tabel[item] = ++v_id;
        temp_v.id = v_id;
        temp_v.value.l = item;
        comm_subgraph.addVertex(temp_v);
        addEdge_safe(comm_subgraph, 1, v_id);

        // 查询点对应的查询计划点
        query_plan_vec[v_id - 1].id = temp_v.id;
        query_plan_vec[v_id - 1].l = temp_v.value.l;

        AdjItem tmp_adj;
        tmp_adj.id = v_id;
        tmp_adj.l = item;
        query_plan_vec[0].child.push_back(tmp_adj);
        tmp_adj.id = query_plan_vec[0].id;
        tmp_adj.l = query_plan_vec[0].l;
        query_plan_vec[v_id - 1].parent.push_back(tmp_adj);
      }

      // 确定公共结构与每个查询图的映射关系
      for (int i = 0; i < query_vertexs.size(); i++)
      {
        vector<AdjItem> &adj2 = query_graph_table[query_vertexs[i]]->value.adj;
        size_t second_level_num = plan_order_map[query_vertexs[i]][1].size(); // 第二层的查询点数量
        QueryPlanVertexVecList &order = q[query_vertexs[i]];
        QueryPlanVertexVecList second_level(order.begin() + 1, order.begin() + second_level_num + 1); // 第二层的查询计划点
        order.erase(order.begin() + 1, order.begin() + second_level_num + 1);
        hash_map<Label, QueryPlanVertex> cur_query_graph_comm_vet; // 当前查询图第二层公共的查询计划点

        for (auto it = second_level.begin(); it != second_level.end(); /**/)
        {
          auto it2 = id_tabel.find(it->l);
          if (it2 != id_tabel.end() /* 当前标签属于公共点 */
              && cur_query_graph_comm_vet.find(it->l) == cur_query_graph_comm_vet.end() /* 当前标签没有记录 */)
          {
            group.second->map_table[it->id] = it2->second;
            cur_query_graph_comm_vet[it->l] = *it;
            it = second_level.erase(it); // 在 second_level 中删除公共点，从而使得 second_level 中全部是特定点
          }
          else
          {
            it++;
          }
        }
        // 重排序，将公共部分顶点的顺序放在最前面
        int pos = 1;
        for (const auto &v : cur_query_graph_comm_vet)
        {
          order.insert(order.begin() + (pos++), v.second); // 插入第二层公共部分
        }
        order.insert(order.begin() + pos, second_level.begin(), second_level.end()); // 插入第二层非公共部分
      }

      // 确定公共的非树边
      bool has_non_tree_edge = true;                              // 标记是否有非树边
      hash_set<pair<Label, Label>, pair_hash> comm_non_tree_edge; // 公共的非树边集合（边由两个端点的标签组成）
      for (int i = 0; i < query_vertexs.size(); i++)
      {
        const hash_set<pair<VertexID, VertexID>, pair_hash> &edge = edge_vec_table[query_vertexs[i]][1];
        if (edge.empty())
        {
          has_non_tree_edge = false;
          break;
        }

        if (comm_non_tree_edge.empty())
        {
          // 将 id 转换成标签
          for (const auto &e : edge)
          {
            comm_non_tree_edge.insert(
                make_pair(query_graph_table[e.first]->value.l, query_graph_table[e.second]->value.l));
          }
        }
        else
        {
          // 更新公共的非树边集合
          hash_set<pair<Label, Label>, pair_hash> new_non_tree_edge;
          for (const auto &e : edge)
          {
            pair<Label, Label> label_e = make_pair(query_graph_table[e.first]->value.l, query_graph_table[e.second]->value.l); // 标签组成的边
            if (comm_non_tree_edge.find(label_e) != comm_non_tree_edge.end())
              new_non_tree_edge.insert(label_e);
          }
          comm_non_tree_edge.swap(new_non_tree_edge);
          if (comm_non_tree_edge.empty())
          {
            has_non_tree_edge = false;
            break;
          }
        }
      }

      if (has_non_tree_edge)
      {
        // 从公共子图中取出公共非树边相应的顶点，然后在公共子图中添加边
        for (const auto &e : comm_non_tree_edge)
        {
          VertexID id1 = id_tabel.find(e.first)->second;
          VertexID id2 = id_tabel.find(e.second)->second;
          addEdge_safe(comm_subgraph, id1, id2);

          AdjItem tmp_adj;
          tmp_adj.l = e.second;
          tmp_adj.id = id2;
          query_plan_vec[id1 - 1].partner.push_back(tmp_adj);
          tmp_adj.l = e.first;
          tmp_adj.id = id1;
          query_plan_vec[id2 - 1].partner.push_back(tmp_adj);
        }
      }

      comm_query_plan_map.insert(make_pair(group.first, query_plan_vec));
    }

    // for (const auto &item : comm_query_plan_map)
    // {
    //     cout << "查询组 " << item.first << " 的查询计划点：" << endl;

    //     for (const auto &pv : item.second)
    //     {
    //         cout << "查询计划点：(" << pv.id << "," << pv.l << ")" << endl;
    //         cout << "父节点：";
    //         for (const auto &v : pv.parent)
    //         {
    //             cout << "(" << v.id << "," << v.l << ") ";
    //         }
    //         cout << endl;
    //         cout << "兄弟节点：";
    //         for (const auto &v : pv.partner)
    //         {
    //             cout << "(" << v.id << "," << v.l << ") ";
    //         }
    //         cout << endl;
    //         cout << "子节点：";
    //         for (const auto &v : pv.child)
    //         {
    //             cout << "(" << v.id << "," << v.l << ") ";
    //         }
    //         cout << endl;
    //     }
    // }

    // 每个查询图的查询点的计划
    hash_map<VertexID, QueryPlanVertexVecList>::iterator it;
    it = q.begin();
    while (it != q.end())
    {
      QueryPlanVertexVecList order = it->second;
      VertexID indextID = it->first;
      // QueryGroup* group_ptr = lsh_query_graph_group_table[it->first];            //查询组
      MatchingQueryPlancomm(order, combine_tag_table, indextID);
      ++it;
    }

    // 公共查询组的查询计划
    //      hash_map<int, vector<QueryPlanVertex>> comm_query_plan_map;
    hash_map<int, vector<QueryPlanVertex>>::iterator it2;
    it2 = comm_query_plan_map.begin();
    while (it2 != comm_query_plan_map.end())
    {

      QueryPlanVertexVecList order = it2->second;
      VertexID indextID = it2->first;
      MatchingQueryPlancomm(order, comm_combine_tag_table, indextID);

      ++it2;
    }

    comm_check_information(query_graph_group, comm_combine_tag_table, combine_tag_table, q, comm_query_plan_map);
  }
#endif

  /**
   * 生成查询计划，确定查询顶点顺序
   */
  virtual void generateQueryPlan(VTable &query_graph_table, VertexVec &vec,
                                 QueryVertexVec &order_list, QueryPlanVertexVec &plan_order_list,
                                 QueryPlanVertexVecList &plan_list, hash_map<KeyT, QueryPlanVertex> &query_plan_vertex_table,
                                 vector<int> &query_vertex_tag_list, bool &query_last, EdgeVector &edge_vec)
  {
    // 选择最佳根顶点，广度遍历查询图
    hash_map<VertexID, vector<query_judge>> &combine_tag_table = *(hash_map<VertexID, vector<query_judge>> *)global_query_combine_tag;
    double best_cost = numeric_limits<double>::max();
    double cost = 0.0;

    query_profiles::Policy runtime;
    const bool single_query = query_vertexes.size() == 1;
    if (query_profiles::enabled) {
      runtime = query_profiles::select(vec, single_query);
      profile_hit = runtime.hit;
    }
    const bool prefer_constant = query_profiles::enabled
        ? runtime.rule == query_profiles::Constant : ENABLE_LUBM_Q2_Q4_Q5_Q6 == 1;
    auto constant_cost = [&](const QueryVertex &v) -> double {
      if (!prefer_constant || v.value.l < 0 || v.value.adj.empty()) return 0.0;
      auto found = data_vertex_label_frequency.find(v.value.l);
      if (found == data_vertex_label_frequency.end()) return 0.0;
      return static_cast<double>(found->second) / v.value.adj.size();
    };
    QueryVertex *root_from = NULL, *root_to = NULL; // 根顶点
    for (const auto &v1 : vec)
    {
      const double cost1 = constant_cost(*v1);

      for (const auto &v2_adj : v1->value.adj)
      {
        VertexID v2_id = v2_adj.id;
        VertexT *v2 = query_graph_table[v2_id];
        EdgeLabel el = v2_adj.el;

        const double cost2 = constant_cost(*v2);

        if (prefer_constant) {
          if (NULL == root_from || NULL == root_to)
          {
            if (EdgeDirect::OUT == v2_adj.d)
              root_from = v1, root_to = v2;
            else
              root_from = v2, root_to = v1;
          }
          if (v1->id > 0 && v2->id > 0)
          {
            cost = min(cost1, cost2);
            if (best_cost > cost)
            {
              best_cost = cost;
              if (cost1 < cost2)
                root_from = v1, root_to = v2;
              else
                root_from = v2, root_to = v1;
            }
          }
          else if (v1->id > 0)
          {
            cost = cost1;
            if (best_cost > cost)
            {
              best_cost = cost;
              root_from = v1, root_to = v2;
            }
          }
          else if (v2->id > 0)
          {
            cost = cost2;
            if (best_cost > cost)
            {
              best_cost = cost;
              root_from = v2, root_to = v1;
            }
          }
          else
          {
            // 不处理
          }
        } else {
          cost = query_profiles::enabled ? query_profiles::query_predicates.at(el) : data_edge_label_frequency[el];
          if (cost < best_cost)
          {
            best_cost = cost;
            if (EdgeDirect::IN == v2_adj.d)
              root_from = v1, root_to = v2;
            else if (EdgeDirect::OUT == v2_adj.d)
              root_from = v2, root_to = v1;
          }
        }
      }
    }

    query_profiles::FixedAnchor fixed_anchor;
    if (query_profiles::enabled && root_from && root_to) {
      fixed_anchor = query_profiles::choose_anchor(runtime, vec, query_graph_table, local_table,
                                                   query_profiles::query_predicates, single_query, root_from, root_to);
      if (!runtime.hit && single_query) choose_general_operator(vec, *root_from, *root_to, fixed_anchor);
      // The root matcher can emit every role of a binding. Count-only
      // operators may replace whole branches with scalar multiplicities.
      if (binding_rows::current) edge_run::mode = edge_run::Root;
      query_profiles::report(runtime, *root_from, *root_to);
    }

    vector<QueryVertex> first_level;  // 记录第一层的顶点，实际即记录根顶点
    int pop_num = 0;                  // 记录每层出队元素的个数
    int current_level_vertex_num = 1; // 记录当前层的顶点个数，第一层只有根顶点，所以默认为 1
    int next_level_vertex_num = 0;    // 记录下一层的顶点个数
    int level_num = 0;                // 层数
    // hash_set<AdjItem, AdjItemHash> visisted;          // 标记已访问过的顶点（注意，如果查询图V1-V2之间有多条边，vis就应该是AdjItem的hashset）
    hash_set<KeyT> visisted; // 标记已访问过的顶点
    queue<QueryVertex *> q;  // 辅助队列

    // q.push(root); // 查询图的根顶点入队
    // visisted.insert(root->id);
    // order_list.push_back(first_level);

    q.push(root_from); // 查询图的 根边-起点 入队
    // visisted.insert({root_from->id, -1, EdgeDirect::IN, -1}); // 给根顶点虚拟一条入边，形成AdjItem
    visisted.insert(root_from->id); // 给根顶点虚拟一条入边，形成AdjItem
    order_list.push_back(first_level);

    if (root_to != root_from)
    {
      q.push(root_to);
      visisted.insert(root_to->id);
      ++next_level_vertex_num;
    }

    while (!q.empty())
    {
      QueryVertex *v = q.front();
      q.pop();
      pop_num++;
      order_list[level_num].push_back(*v);

      // 遍历 v 的邻接表，将未访问的顶点加入到队列中
      vector<AdjItem> &nbs = v->value.adj;
      // 存储 v 的邻居点
      for (int i = 0; i < nbs.size(); i++)
      {
        // if (visisted.find(nbs[i]) == visisted.end())
        if (visisted.find(nbs[i].id) == visisted.end())
        {
          q.push(query_graph_table[nbs[i].id]);
          // visisted.insert(nbs[i]);
          visisted.insert(nbs[i].id);
          next_level_vertex_num++;
        }
      }

      // 判断是否遍历完一层
      if (pop_num == current_level_vertex_num)
      {
        // 已遍历完当前层，则将计数重置，准备遍历下一层
        pop_num = 0;
        current_level_vertex_num = next_level_vertex_num;
        next_level_vertex_num = 0;

        // 判断是否为最后一层
        if (!q.empty())
        {
          level_num++;
          // 不是最后一层，则向 order 中添加一个 vector 用于保存下一层的顶点
          vector<QueryVertex> next_level; // 存储下一层的查询顶点
          order_list.push_back(next_level);
        }
      }
    }

    if (!runtime.hit && (filter_input_edges || resident_index) && !general_direct && !edge_run::selected_empty)
      general_query::order_levels(order_list, root_to->id, query_profiles::query_predicates);
    if (binding_rows::current) binding_rows::current->order_projection(order_list);

    // 生成查询计划
    for (int i = 0; i < order_list.size(); i++)
    {
      vector<QueryVertex> &order = order_list[i];
      vector<QueryPlanVertex> plan_vertex_list;

      hash_set<pair<VertexID, VertexID>, pair_hash> edge;
      for (int j = 0; j < order.size(); j++)
      {
        // 将查询图的中查询点转换成查询计划点
        QueryVertex &v = order[j];
        QueryPlanVertex qpv;
        qpv.id = v.id;
        qpv.l = v.value.l;

        // 确定父节点
        if (i > 0)
        {
          intersect_vertex(v.value.adj, order_list[i - 1], qpv.parent);
        }

        for (const auto &item : v.value.adj)
          if (item.id == v.id && item.d == EdgeDirect::OUT)
            qpv.self_edges.push_back(item.el);

        if (i != 0)
        {
          intersect_vertex(v.value.adj, order_list[i], qpv.partner);
          auto &partners = qpv.partner;
          partners.erase(remove_if(partners.begin(), partners.end(), [&](const AdjItem &item) {
            return item.id == v.id;
          }), partners.end());
          for (const auto &item : partners)
            edge.insert(minmax(v.id, item.id));
        }

        // 确定子节点
        if (i < order_list.size() - 1)
        {
          intersect_vertex(v.value.adj, order_list[i + 1], qpv.child);
        }

        plan_vertex_list.push_back(qpv);
        query_plan_vertex_table.insert(make_pair(qpv.id, qpv));
      }

      plan_order_list.push_back(plan_vertex_list);

      edge_vec.push_back(edge);
    }

    // 查询计划公共
    //  cout << "查询计划点序" <<endl;
#if ENABLE_QUERY_GROUP_COMBINE == 1
    for (int k = 0; k < plan_order_list.size(); k++)
    {
      for (int j = 0; j < plan_order_list[k].size(); j++)
      {
        int degree = plan_order_list[k][j].child.size() + plan_order_list[k][j].parent.size() + plan_order_list[k][j].partner.size();
        plan_order_list[k][j].degree = degree;
        plan_list.push_back(plan_order_list[k][j]);
        //    cout << plan_order_list[k][j].id<<" ";
      }
    }
    // cout <<endl;
#endif

    // 没有公共部分
#if ENABLE_QUERY_GROUP_COMBINE == 0
    MatchingQueryPlan(plan_order_list, plan_list, combine_tag_table, query_last);
#endif

    edge_run::apply_grouping_control(single_query);
    if (binding_rows::current) binding_rows::current->set_plan(plan_list);
    if (edge_run::mode != edge_run::Root && !edge_run::selected_empty) {
      const AdjItem *anchor = nullptr;
      auto frequency = [&](int predicate) {
        return (filter_input_edges || resident_index) ? query_profiles::query_predicates.at(predicate)
                                                     : data_edge_label_frequency[predicate];
      };
      for (const auto &edge : root_from->value.adj) {
        if (edge.id != root_to->id) continue;
        if (fixed_anchor.found && edge.el == fixed_anchor.predicate && edge.d == fixed_anchor.direction) {
          anchor = &edge;
          break;
        }
        if (query_profiles::has_anchor(runtime.rule) && edge.el == runtime.predicate &&
            (runtime.rule != query_profiles::Reciprocal || edge.d == EdgeDirect::OUT)) { anchor = &edge; break; }
        if (!anchor || frequency(edge.el) < frequency(anchor->el)) anchor = &edge;
      }
      if (!anchor) throw logic_error("missing query anchor");
      auto inserted = edge_run::programs.emplace(root_from->id, edge_run::Program(
          plan_list, query_graph_table, root_to->id, *anchor));
      if (_my_rank == 0 && edge_run::stats) {
        std::ostringstream order;
        for (const auto &role : inserted.first->second.roles) order << role.id << ',';
        std::fprintf(stderr, "EDGE_PLAN first=%d second=%d predicate=%d dir=%d roles=%s grouping=%s batch=%d shuffle=%d\n",
                     root_from->id, root_to->id, anchor->el, static_cast<int>(anchor->d),
                     order.str().c_str(), edge_run::mode_names[edge_run::mode], edge_run::batch,
                     edge_run::shuffle_groups);
      }
    }

#ifndef RELEASE
    for (const auto &pv : plan_list)
    {
      cout << pv.id << " ";
    }
    cout << endl;
#endif

#if ENABLE_DEBUG
    // 输出查询计划
    for (const auto &pv_list : plan_order_list)
    {
      for (const auto &pv : pv_list)
      {
        cout << "查询计划点：(" << pv.id << "," << pv.l << ")" << endl;
        cout << "父节点：";
        for (const auto &v : pv.parent)
        {
          cout << "(" << v.id << "," << v.l << ") ";
        }
        cout << endl;
        cout << "兄弟节点：";
        for (const auto &v : pv.partner)
        {
          cout << "(" << v.id << "," << v.l << ") ";
        }
        cout << endl;
        cout << "子节点：";
        for (const auto &v : pv.child)
        {
          cout << "(" << v.id << "," << v.l << ") ";
        }
        cout << endl;
      }
    }

    cout << "###########" << _num_workers << "############" << endl;

#endif
  }
};

#endif
