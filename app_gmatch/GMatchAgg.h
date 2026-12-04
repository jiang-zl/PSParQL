#ifndef GMATCHAGG_H_
#define GMATCHAGG_H_

#include "subg-dev.h"
#include "BindingSink.h"

/**
 * 统计子图匹配的数量
 */
class GMatchAgg : public Aggregator<hash_map<VertexID, size_t>, hash_map<VertexID, size_t>, hash_map<VertexID, size_t>> // all args are counts
{
private:
  hash_map<VertexID, size_t> part_count;
  hash_map<VertexID, size_t> sum_count;

public:
  // 初始化part_count和sum_count为0
  virtual void init()
  {
    // sum = count = 0;
    for (auto &count0 : part_count)
    {
      part_count[count0.first] = 0;
    }

    for (auto &count0 : sum_count)
    {
      sum_count[count0.first] = 0;
    }
  }

  virtual void init_udf(hash_map<VertexID, size_t> &prev)
  {
    // sum = 0;确保prev中的sum_count为0
    for (auto &count0 : sum_count)
    {
      sum_count[count0.first] = 0;
    }
  }

  virtual void aggregate_udf(hash_map<VertexID, size_t> &task_count)
  {
    // count += task_count;
    for (auto &count : task_count)
    {
      edge_run::add_count(part_count[count.first], count.second);
    }
  }

  virtual void stepFinal_udf(hash_map<VertexID, size_t> &partial_count)
  {
    // sum += partial_count; //add all other machines' counts (not master's)
    for (auto &p_count : partial_count)
    {
      edge_run::add_count(sum_count[p_count.first], p_count.second);
    }
  }

  virtual void finishPartial_udf(hash_map<VertexID, size_t> &collector)
  {
    // collector = count;
    for (auto &p_count : part_count)
    {
      collector[p_count.first] += p_count.second;
    }
  }

  virtual void finishFinal_udf(hash_map<VertexID, size_t> &collector)
  {
    // sum += count; //add master itself's count
    // if (_my_rank == MASTER_RANK)
    //     cout << "结果：the # of matched graph = " << sum << endl;
    // collector = sum;

    for (auto &count0 : part_count)
    {
      edge_run::add_count(sum_count[count0.first], count0.second);
    }

    // 边聚合边输出
    // if (_my_rank == MASTER_RANK){
    //     for(auto &count1 : sum_count){
    //         cout << "结果：the root "<<count1.first <<" of matched graph = " << count1.second << endl;
    //     }
    // }

    // 聚合完修改collector
    for (auto &p_count : sum_count)
    {
      collector[p_count.first] = p_count.second;
    }
  }

  virtual void printFinal_udf(const hash_map<VertexID, size_t> &result)
  {
    if (_my_rank == MASTER_RANK && !binding_rows::current)
    {
      const auto &plans = *static_cast<const hash_map<VertexID, QueryPlanVertexVecList> *>(global_query_plan_vertex_order_list);
      for (const auto &plan : plans)
      {
        auto it = result.find(plan.first);
        std::printf("the number of matching results for query is: %zu\n",
                    it == result.end() ? size_t(0) : it->second);
      }
      std::fflush(stdout);
      // cout << "count1:" << result.size() << endl;
    }
  }
};

/**
class GMatchAgg : public Aggregator<size_t, size_t, size_t> //all args are counts
{
private:
    size_t count;
    size_t sum;

public:
    virtual void init()
    {
        sum = count = 0;
    }

    virtual void init_udf(size_t &prev)
    {
        sum = 0;
    }

    virtual void aggregate_udf(size_t &task_count)
    {
        count += task_count;
    }

    virtual void stepFinal_udf(size_t &partial_count)
    {
        sum += partial_count; //add all other machines' counts (not master's)
    }

    virtual void finishPartial_udf(size_t &collector)
    {
        collector = count;
    }

    virtual void finishFinal_udf(size_t &collector)
    {
        sum += count; //add master itself's count
        if (_my_rank == MASTER_RANK)
            cout << "结果：the # of matched graph = " << sum << endl;
        collector = sum;
    }
};
*/

#endif
