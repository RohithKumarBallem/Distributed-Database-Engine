#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "ddb/wal.hpp"

namespace ddb::raft {

struct Entry {
    uint64_t term;
    std::string command;
};

struct Message {
    enum class Type { RequestVote, VoteReply, Append, AppendReply } type;
    int from, to;
    uint64_t term = 0;
    uint64_t index = 0;      // last log index / previous index / match index
    uint64_t log_term = 0;   // term at `index`
    uint64_t commit = 0;
    bool ok = false;
    std::vector<Entry> entries;
};

enum class Role { Follower, Candidate, Leader };

// One Raft replica: leader election and log replication, with term, vote and log
// persisted to a write-ahead log so a restarted replica rejoins safely.
class Node {
public:
    using Apply = std::function<void(const std::string&)>;
    Node(int id, int cluster_size, std::string wal_path, Apply apply, uint64_t seed);

    void tick(std::vector<Message>& out);
    void receive(const Message& m, std::vector<Message>& out);
    bool propose(const std::string& command, std::vector<Message>& out);  // leader only

    int id() const { return id_; }
    Role role() const { return role_; }
    uint64_t term() const { return term_; }
    uint64_t commit_index() const { return commit_; }
    uint64_t last_index() const { return log_.size(); }  // log indexes are 1-based

private:
    uint64_t term_at(uint64_t index) const { return index == 0 ? 0 : log_[index - 1].term; }
    void persist_meta();
    void persist_entry(const Entry& e);
    void truncate_log(uint64_t size);
    void become_follower(uint64_t term);
    void start_election(std::vector<Message>& out);
    void send_append(int peer, std::vector<Message>& out);
    void advance_commit();
    void apply_committed();
    void reset_timer();

    int id_, n_;
    Wal wal_;
    Apply apply_;
    std::mt19937_64 rng_;
    Role role_ = Role::Follower;
    uint64_t term_ = 0, commit_ = 0, applied_ = 0;
    int voted_for_ = -1;
    std::vector<Entry> log_;
    std::vector<uint64_t> next_, match_;
    std::set<int> votes_;
    int timer_ = 0, heartbeat_ = 0;
};

// A replica group connected by a simulated, deterministic network that tests can
// partition. Time advances only through step().
class Group {
public:
    using ApplyFactory = std::function<Node::Apply(int replica)>;
    Group(int size, std::string dir, ApplyFactory factory, uint64_t seed);

    void step(int ticks = 1);
    int leader() const;  // -1 if no connected leader
    bool propose(const std::string& command, int max_ticks = 500);  // true once committed
    void crash(int replica);
    void restart(int replica);  // rebuilds state by replaying its log
    void isolate(int replica, bool isolated);
    bool alive(int replica) const { return nodes_[static_cast<size_t>(replica)] != nullptr; }
    const Node& node(int replica) const { return *nodes_[static_cast<size_t>(replica)]; }
    int size() const { return static_cast<int>(nodes_.size()); }

private:
    std::string wal_path(int replica) const;
    std::string dir_;
    ApplyFactory factory_;
    uint64_t seed_;
    std::vector<std::unique_ptr<Node>> nodes_;
    std::set<int> isolated_;
    std::deque<Message> network_;
};

}  // namespace ddb::raft
