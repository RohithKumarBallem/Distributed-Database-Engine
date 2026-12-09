#include "ddb/raft.hpp"

#include <algorithm>
#include <sstream>

namespace ddb::raft {
namespace {
constexpr int kElectionMin = 10, kElectionMax = 20, kHeartbeat = 3;
}

Node::Node(int id, int cluster_size, std::string wal_path, Apply apply, uint64_t seed)
    : id_(id), n_(cluster_size), wal_(std::move(wal_path)), apply_(std::move(apply)), rng_(seed),
      next_(static_cast<size_t>(cluster_size), 1), match_(static_cast<size_t>(cluster_size), 0) {
    for (const auto& rec : wal_.replay()) {
        std::istringstream in(rec);
        char kind = 0;
        in >> kind;
        if (kind == 'M') in >> term_ >> voted_for_;
        else if (kind == 'E') {
            Entry e{0, ""};
            in >> e.term;
            in.get();
            std::getline(in, e.command, '\0');
            log_.push_back(std::move(e));
        } else if (kind == 'T') {
            size_t size = 0;
            in >> size;
            log_.resize(std::min(size, log_.size()));
        }
    }
    reset_timer();
}

void Node::persist_meta() { wal_.append("M " + std::to_string(term_) + " " + std::to_string(voted_for_)); }
void Node::persist_entry(const Entry& e) { wal_.append("E " + std::to_string(e.term) + " " + e.command); }
void Node::truncate_log(uint64_t size) {
    log_.resize(size);
    wal_.append("T " + std::to_string(size));
}

void Node::reset_timer() {
    timer_ = kElectionMin + static_cast<int>(rng_() % (kElectionMax - kElectionMin));
}

void Node::become_follower(uint64_t term) {
    if (term > term_) {
        term_ = term;
        voted_for_ = -1;
        persist_meta();
    }
    role_ = Role::Follower;
}

void Node::start_election(std::vector<Message>& out) {
    role_ = Role::Candidate;
    ++term_;
    voted_for_ = id_;
    persist_meta();
    votes_ = {id_};
    reset_timer();
    for (int p = 0; p < n_; ++p)
        if (p != id_) out.push_back({Message::Type::RequestVote, id_, p, term_, last_index(), term_at(last_index()), 0, false, {}});
}

void Node::send_append(int peer, std::vector<Message>& out) {
    const uint64_t prev = next_[static_cast<size_t>(peer)] - 1;
    Message m{Message::Type::Append, id_, peer, term_, prev, term_at(prev), commit_, false, {}};
    for (uint64_t i = prev; i < log_.size() && m.entries.size() < 64; ++i) m.entries.push_back(log_[i]);
    out.push_back(std::move(m));
}

void Node::tick(std::vector<Message>& out) {
    if (role_ == Role::Leader) {
        if (--heartbeat_ <= 0) {
            heartbeat_ = kHeartbeat;
            for (int p = 0; p < n_; ++p)
                if (p != id_) send_append(p, out);
        }
    } else if (--timer_ <= 0) {
        start_election(out);
    }
}

bool Node::propose(const std::string& command, std::vector<Message>& out) {
    if (role_ != Role::Leader) return false;
    log_.push_back({term_, command});
    persist_entry(log_.back());
    match_[static_cast<size_t>(id_)] = last_index();
    for (int p = 0; p < n_; ++p)
        if (p != id_) send_append(p, out);
    advance_commit();
    return true;
}

// Commit the highest index replicated on a majority, only for entries of the current term.
void Node::advance_commit() {
    for (uint64_t i = last_index(); i > commit_; --i) {
        if (term_at(i) != term_) break;
        int count = 0;
        for (int p = 0; p < n_; ++p) count += (p == id_ || match_[static_cast<size_t>(p)] >= i) ? 1 : 0;
        if (count * 2 > n_) { commit_ = i; break; }
    }
    apply_committed();
}

void Node::apply_committed() {
    while (applied_ < commit_) {
        const auto& e = log_[applied_++];
        if (!e.command.empty() && apply_) apply_(e.command);
    }
}

void Node::receive(const Message& m, std::vector<Message>& out) {
    if (m.term > term_) become_follower(m.term);
    switch (m.type) {
        case Message::Type::RequestVote: {
            const bool up_to_date = m.log_term > term_at(last_index()) ||
                                    (m.log_term == term_at(last_index()) && m.index >= last_index());
            const bool grant = m.term == term_ && up_to_date && (voted_for_ == -1 || voted_for_ == m.from);
            if (grant) {
                voted_for_ = m.from;
                persist_meta();
                reset_timer();
            }
            out.push_back({Message::Type::VoteReply, id_, m.from, term_, 0, 0, 0, grant, {}});
            break;
        }
        case Message::Type::VoteReply:
            if (role_ == Role::Candidate && m.term == term_ && m.ok) {
                votes_.insert(m.from);
                if (static_cast<int>(votes_.size()) * 2 > n_) {
                    role_ = Role::Leader;
                    std::fill(next_.begin(), next_.end(), last_index() + 1);
                    std::fill(match_.begin(), match_.end(), 0);
                    heartbeat_ = 0;
                    propose("", out);  // no-op entry lets earlier-term entries commit
                }
            }
            break;
        case Message::Type::Append: {
            if (m.term < term_) {
                out.push_back({Message::Type::AppendReply, id_, m.from, term_, 0, 0, 0, false, {}});
                break;
            }
            role_ = Role::Follower;
            reset_timer();
            if (m.index > last_index() || term_at(m.index) != m.log_term) {
                out.push_back({Message::Type::AppendReply, id_, m.from, term_, std::min(m.index, last_index() + 1), 0, 0, false, {}});
                break;
            }
            uint64_t at = m.index;
            for (const auto& e : m.entries) {
                ++at;
                if (at <= last_index() && term_at(at) == e.term) continue;
                if (at <= last_index()) truncate_log(at - 1);
                log_.push_back(e);
                persist_entry(e);
            }
            commit_ = std::max(commit_, std::min(m.commit, at));
            apply_committed();
            out.push_back({Message::Type::AppendReply, id_, m.from, term_, at, 0, 0, true, {}});
            break;
        }
        case Message::Type::AppendReply: {
            if (role_ != Role::Leader || m.term != term_) break;
            const auto p = static_cast<size_t>(m.from);
            if (m.ok) {
                match_[p] = std::max(match_[p], m.index);
                next_[p] = match_[p] + 1;
                advance_commit();
                if (next_[p] <= last_index()) send_append(m.from, out);
            } else {
                next_[p] = std::max<uint64_t>(1, std::min(next_[p] - 1, m.index));
                send_append(m.from, out);
            }
            break;
        }
    }
}

Group::Group(int size, std::string dir, ApplyFactory factory, uint64_t seed)
    : dir_(std::move(dir)), factory_(std::move(factory)), seed_(seed), nodes_(static_cast<size_t>(size)) {
    for (int i = 0; i < size; ++i) restart(i);
}

std::string Group::wal_path(int replica) const { return dir_ + "/replica" + std::to_string(replica) + ".wal"; }

void Group::restart(int r) {
    nodes_[static_cast<size_t>(r)] =
        std::make_unique<Node>(r, size(), wal_path(r), factory_(r), seed_ * 31 + static_cast<uint64_t>(r));
}
void Group::crash(int r) { nodes_[static_cast<size_t>(r)].reset(); }
void Group::isolate(int r, bool on) {
    if (on) isolated_.insert(r);
    else isolated_.erase(r);
}

void Group::step(int ticks) {
    for (int t = 0; t < ticks; ++t) {
        std::vector<Message> out;
        for (auto& n : nodes_)
            if (n) n->tick(out);
        std::deque<Message> queue(network_);
        network_.clear();
        queue.insert(queue.end(), out.begin(), out.end());
        // deliver everything, including replies, within this tick
        for (int hops = 0; !queue.empty() && hops < 100000; ++hops) {
            const Message m = queue.front();
            queue.pop_front();
            if (isolated_.count(m.from) || isolated_.count(m.to) || !nodes_[static_cast<size_t>(m.to)]) continue;
            std::vector<Message> replies;
            nodes_[static_cast<size_t>(m.to)]->receive(m, replies);
            queue.insert(queue.end(), replies.begin(), replies.end());
        }
    }
}

int Group::leader() const {
    int best = -1;
    for (const auto& n : nodes_)
        if (n && n->role() == Role::Leader && !isolated_.count(n->id()) &&
            (best < 0 || n->term() > nodes_[static_cast<size_t>(best)]->term()))
            best = n->id();
    return best;
}

bool Group::propose(const std::string& command, int max_ticks) {
    for (int waited = 0; waited < max_ticks; ++waited) {
        const int l = leader();
        if (l >= 0) {
            std::vector<Message> out;
            auto& node = *nodes_[static_cast<size_t>(l)];
            if (node.propose(command, out)) {
                const uint64_t index = node.last_index(), term = node.term();
                network_.insert(network_.end(), out.begin(), out.end());
                for (; waited < max_ticks; ++waited) {
                    step();
                    const auto& n = nodes_[static_cast<size_t>(l)];
                    if (!n || n->term() != term) return false;  // leadership lost: outcome unknown
                    if (n->commit_index() >= index) return true;
                }
                return false;
            }
        }
        step();
    }
    return false;
}

}  // namespace ddb::raft
