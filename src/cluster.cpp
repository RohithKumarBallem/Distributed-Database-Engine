#include "ddb/cluster.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <sstream>
#include <stdexcept>

namespace ddb {
namespace {

// Commands: "C name index col,col,..." creates a table; "I name v v ..." inserts.
void apply_command(Catalog& cat, const std::string& cmd) {
    std::istringstream in(cmd);
    char kind = 0;
    std::string name;
    in >> kind >> name;
    if (kind == 'C') {
        std::string index, cols, c;
        in >> index >> cols;
        std::istringstream cs(cols);
        std::vector<std::string> names;
        while (std::getline(cs, c, ',')) names.push_back(c);
        Table t(name, names);
        if (index != "-") t.create_index(index);
        cat[name] = std::move(t);
    } else if (kind == 'I') {
        std::vector<int64_t> row;
        for (int64_t v; in >> v;) row.push_back(v);
        cat.at(name).append(row);
    }
}

}  // namespace

Cluster::Cluster(std::string dir, int shards, int replicas, EngineOptions opt)
    : engine_(opt), data_(static_cast<size_t>(shards), std::vector<Catalog>(static_cast<size_t>(replicas))) {
    if (shards < 1 || replicas < 1) throw std::runtime_error("need at least one shard and replica");
    for (int s = 0; s < shards; ++s) {
        const std::string sdir = dir + "/shard" + std::to_string(s);
        std::filesystem::create_directories(sdir);
        auto factory = [this, s](int r) -> raft::Node::Apply {
            auto& cat = data_[static_cast<size_t>(s)][static_cast<size_t>(r)];
            cat.clear();  // a (re)started replica rebuilds from its log
            return [&cat](const std::string& cmd) { apply_command(cat, cmd); };
        };
        groups_.push_back(std::make_unique<raft::Group>(replicas, sdir, factory, static_cast<uint64_t>(s) + 1));
    }
}

int Cluster::shard_of(int64_t key) const {
    uint64_t x = static_cast<uint64_t>(key) * 0x9E3779B97F4A7C15ull;
    return static_cast<int>((x >> 32) % groups_.size());
}

void Cluster::create_table(const std::string& name, const std::vector<std::string>& cols, const std::string& index_col) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string cmd = "C " + name + " " + (index_col.empty() ? "-" : index_col) + " ";
    for (size_t i = 0; i < cols.size(); ++i) cmd += (i ? "," : "") + cols[i];
    for (auto& g : groups_)
        if (!g->propose(cmd)) throw std::runtime_error("create table: no quorum");
}

void Cluster::execute_insert(const Insert& ins) {
    std::lock_guard<std::mutex> lock(mu_);
    if (ins.values.empty()) throw std::runtime_error("insert needs values");
    const int s = shard_of(ins.values[0]);
    auto& g = *groups_[static_cast<size_t>(s)];
    // validate before replicating: a bad command must never enter the log
    if (g.leader() < 0) g.step(100);
    const int leader = g.leader();
    if (leader < 0) throw std::runtime_error("shard " + std::to_string(s) + " has no leader (no quorum)");
    auto& cat = data_[static_cast<size_t>(s)][static_cast<size_t>(leader)];
    auto it = cat.find(ins.table);
    if (it == cat.end()) throw std::runtime_error("no such table " + ins.table);
    if (it->second.columns().size() != ins.values.size()) throw std::runtime_error("wrong number of values");
    std::string cmd = "I " + ins.table;
    for (auto v : ins.values) cmd += " " + std::to_string(v);
    if (!g.propose(cmd)) throw std::runtime_error("write not committed: shard " + std::to_string(s) + " lacks a quorum");
}

Result Cluster::execute_select(const Select& q) {
    std::lock_guard<std::mutex> lock(mu_);
    if (q.tables.size() != 1) throw std::runtime_error("distributed queries support a single table");
    bool aggregated = q.group_by.has_value();
    for (const auto& it : q.items) aggregated = aggregated || it.agg != Agg::None;

    Select local = q;
    if (aggregated) local.limit.reset();  // limit applies after the merge
    int key_item = -1;
    if (q.group_by) {
        for (size_t i = 0; i < q.items.size(); ++i)
            if (q.items[i].agg == Agg::None && q.items[i].col.column == q.group_by->column) key_item = static_cast<int>(i);
        if (key_item < 0) {  // need the key to merge groups across shards
            local.items.push_back({Agg::None, *q.group_by, false});
            key_item = static_cast<int>(local.items.size()) - 1;
        }
    }
    // COUNT(*) per shard tells empty shards apart from real MIN/MAX values.
    if (aggregated) local.items.push_back({Agg::Count, {}, false});

    Result out;
    std::map<int64_t, std::vector<int64_t>> groups;
    for (size_t s = 0; s < groups_.size(); ++s) {
        auto& g = *groups_[s];
        if (g.leader() < 0) g.step(100);
        const int leader = g.leader();
        if (leader < 0) throw std::runtime_error("shard " + std::to_string(s) + " unavailable");
        Result part = engine_.execute(data_[s][static_cast<size_t>(leader)], local);
        if (out.columns.empty()) {
            out.columns = part.columns;
            out.columns.resize(aggregated ? q.items.size() : part.columns.size());
        }
        for (auto& row : part.rows) {
            if (!aggregated) { out.rows.push_back(row); continue; }
            if (row.back() == 0) continue;
            const int64_t key = q.group_by ? row[static_cast<size_t>(key_item)] : 0;
            auto [it, fresh] = groups.try_emplace(key, row);
            if (fresh) continue;
            for (size_t i = 0; i < q.items.size(); ++i) {
                switch (q.items[i].agg) {
                    case Agg::Count:
                    case Agg::Sum: it->second[i] += row[i]; break;
                    case Agg::Min: it->second[i] = std::min(it->second[i], row[i]); break;
                    case Agg::Max: it->second[i] = std::max(it->second[i], row[i]); break;
                    case Agg::None: break;
                }
            }
        }
    }
    if (aggregated) {
        if (groups.empty() && !q.group_by) groups[0] = std::vector<int64_t>(q.items.size(), 0);
        for (auto& [key, row] : groups) {
            row.resize(q.items.size());
            out.rows.push_back(row);
        }
    }
    if (q.limit && out.rows.size() > *q.limit) out.rows.resize(*q.limit);
    return out;
}

Result Cluster::execute(const std::string& sql) {
    const Statement st = parse(sql);
    if (st.insert) {
        execute_insert(*st.insert);
        return {{"inserted"}, {{1}}};
    }
    return execute_select(*st.select);
}

}  // namespace ddb
