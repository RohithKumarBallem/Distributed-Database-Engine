#pragma once
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "ddb/engine.hpp"
#include "ddb/raft.hpp"

namespace ddb {

// Hash-partitioned tables; every shard is a Raft group of replicas. Writes are
// committed by a majority before they are acknowledged; reads scatter to each
// shard leader and gather the partial results.
class Cluster {
public:
    Cluster(std::string dir, int shards, int replicas, EngineOptions opt = {});
    void create_table(const std::string& name, const std::vector<std::string>& cols, const std::string& index_col = "");
    void execute_insert(const Insert& ins);  // throws if no majority is available
    Result execute_select(const Select& q);  // single-table queries
    Result execute(const std::string& sql);

    raft::Group& shard(int i) { return *groups_[static_cast<size_t>(i)]; }
    int shards() const { return static_cast<int>(groups_.size()); }
    int shard_of(int64_t key) const;

private:
    Engine engine_;
    std::vector<std::vector<Catalog>> data_;  // [shard][replica]
    std::vector<std::unique_ptr<raft::Group>> groups_;
    std::vector<std::string> schema_;  // replayed into a replica before its log
    std::mutex mu_;
};

}  // namespace ddb
