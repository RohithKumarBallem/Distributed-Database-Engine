#include "ddb/optimizer.hpp"

#include <algorithm>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace ddb {
namespace {

// Cost units are "sequential values touched".
constexpr double kSeqRow = 1.0, kExtraPredicate = 0.25, kIndexProbe = 20.0, kRandomRow = 4.0;
constexpr double kBuildRow = 4.0, kProbeRow = 1.0, kOutputRow = 1.0;

const Table& table_of(const Catalog& cat, const std::string& n) {
    auto it = cat.find(n);
    if (it == cat.end()) throw std::runtime_error("no such table " + n);
    return it->second;
}

std::pair<size_t, size_t> resolve(const Catalog& cat, const Select& q, const ColumnRef& r) {
    std::pair<size_t, size_t> found{0, 0};
    int matches = 0;
    for (size_t t = 0; t < q.tables.size(); ++t) {
        if (!r.table.empty() && r.table != q.tables[t]) continue;
        const int c = table_of(cat, q.tables[t]).find_column(r.column);
        if (c >= 0) { found = {t, static_cast<size_t>(c)}; ++matches; }
    }
    if (matches == 0) throw std::runtime_error("unknown column " + r.column);
    if (matches > 1) throw std::runtime_error("ambiguous column " + r.column);
    return found;
}

ScanPlan plan_scan(const Table& t, std::vector<BoundPredicate> preds) {
    ScanPlan s;
    s.table = t.name();
    std::stable_sort(preds.begin(), preds.end(), [](const auto& a, const auto& b) { return a.selectivity < b.selectivity; });
    const double n = static_cast<double>(t.rows());
    double sel = 1.0;
    for (const auto& p : preds) sel *= p.selectivity;
    s.est_rows = n * sel;
    // access path search: sequential scan vs. each usable index
    s.cost = n * (kSeqRow + kExtraPredicate * static_cast<double>(preds.size() > 1 ? preds.size() - 1 : 0));
    for (size_t i = 0; i < preds.size(); ++i) {
        if (preds[i].op != Op::Eq || !t.has_index(preds[i].col)) continue;
        const double matched = n * preds[i].selectivity;
        const double c = kIndexProbe + matched * (kRandomRow + kExtraPredicate * static_cast<double>(preds.size() - 1));
        if (c < s.cost) { s.cost = c; s.index_predicate = static_cast<int>(i); }
    }
    s.predicates = std::move(preds);
    return s;
}

struct Edge {
    size_t a, a_col, b, b_col;
};

struct DpEntry {
    double cost = std::numeric_limits<double>::infinity();
    double rows = 0;
    size_t first = 0;
    std::vector<JoinStep> steps;
};

}  // namespace

double selectivity(const Table& t, size_t col, Op op, int64_t v) {
    const auto s = t.stats(col);
    const double ndv = std::max<double>(1.0, static_cast<double>(s.ndv));
    const double lo = static_cast<double>(s.min), hi = static_cast<double>(s.max), x = static_cast<double>(v);
    const double width = hi - lo + 1.0;
    auto clamp = [](double f) { return std::min(1.0, std::max(0.0, f)); };
    switch (op) {
        case Op::Eq: return (v < s.min || v > s.max) ? 0.0 : 1.0 / ndv;
        case Op::Ne: return clamp(1.0 - 1.0 / ndv);
        case Op::Lt: return clamp((x - lo) / width);
        case Op::Le: return clamp((x - lo + 1.0) / width);
        case Op::Gt: return clamp((hi - x) / width);
        case Op::Ge: return clamp((hi - x + 1.0) / width);
    }
    return 1.0;
}

Plan optimize(const Catalog& cat, const Select& q) {
    const size_t n = q.tables.size();
    if (n == 0 || n > 12) throw std::runtime_error("between 1 and 12 tables are supported");
    std::vector<std::vector<BoundPredicate>> preds(n);
    for (const auto& p : q.where) {
        auto [t, c] = resolve(cat, q, p.col);
        preds[t].push_back({c, p.op, p.value, selectivity(table_of(cat, q.tables[t]), c, p.op, p.value)});
    }
    Plan plan;
    for (size_t t = 0; t < n; ++t) plan.scans.push_back(plan_scan(table_of(cat, q.tables[t]), preds[t]));

    std::vector<Edge> edges;
    for (const auto& j : q.joins) {
        auto [a, ac] = resolve(cat, q, j.left);
        auto [b, bc] = resolve(cat, q, j.right);
        if (a == b) throw std::runtime_error("join condition must reference two tables");
        edges.push_back({a, ac, b, bc});
    }
    if (n > 1 && edges.size() != n - 1) throw std::runtime_error("join graph must be a tree");

    // Join order search: dynamic programming over connected subsets (left-deep plans).
    std::vector<DpEntry> dp(size_t{1} << n);
    for (size_t t = 0; t < n; ++t) dp[size_t{1} << t] = {plan.scans[t].cost, plan.scans[t].est_rows, t, {}};
    for (size_t mask = 1; mask < dp.size(); ++mask) {
        if (dp[mask].cost == std::numeric_limits<double>::infinity()) continue;
        for (const auto& e : edges) {
            for (int dir = 0; dir < 2; ++dir) {
                const size_t in = dir ? e.b : e.a, in_col = dir ? e.b_col : e.a_col;
                const size_t add = dir ? e.a : e.b, add_col = dir ? e.a_col : e.b_col;
                if (!(mask >> in & 1) || (mask >> add & 1)) continue;
                const auto& left = dp[mask];
                const auto& right = plan.scans[add];
                const double ndv = std::max<double>(
                    1.0, static_cast<double>(std::max(table_of(cat, q.tables[in]).stats(in_col).ndv,
                                                      table_of(cat, q.tables[add]).stats(add_col).ndv)));
                const double out = left.rows * right.est_rows / ndv;
                const double cost = left.cost + right.cost + right.est_rows * kBuildRow + left.rows * kProbeRow + out * kOutputRow;
                auto& best = dp[mask | (size_t{1} << add)];
                if (cost < best.cost) {
                    best = {cost, out, left.first, left.steps};
                    best.steps.push_back({add, in, in_col, add_col, out});
                }
            }
        }
    }
    const auto& full = dp.back();
    if (full.cost == std::numeric_limits<double>::infinity()) throw std::runtime_error("tables are not connected by join conditions");
    plan.first = full.first;
    plan.joins = full.steps;
    plan.cost = full.cost;
    return plan;
}

std::string Plan::explain() const {
    std::ostringstream os;
    auto scan = [&](const ScanPlan& s) {
        os << (s.index_predicate >= 0 ? "IndexLookup " : "SeqScan ") << s.table << " filters=" << s.predicates.size()
           << " est_rows=" << static_cast<long long>(s.est_rows + 0.5);
    };
    os << "driver: ";
    scan(scans[first]);
    for (const auto& j : joins) {
        os << "\n  hash join (build: ";
        scan(scans[j.scan]);
        os << ") est_rows=" << static_cast<long long>(j.est_rows + 0.5);
    }
    os << "\ntotal cost=" << static_cast<long long>(cost + 0.5);
    return os.str();
}

}  // namespace ddb
