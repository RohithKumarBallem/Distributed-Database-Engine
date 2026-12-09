#include "ddb/engine.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <unordered_map>

#include "ddb/simd.hpp"

namespace ddb {
namespace {

bool matches(int64_t a, Op op, int64_t b) {
    switch (op) {
        case Op::Eq: return a == b;
        case Op::Ne: return a != b;
        case Op::Lt: return a < b;
        case Op::Le: return a <= b;
        case Op::Gt: return a > b;
        case Op::Ge: return a >= b;
    }
    return false;
}

struct Source {
    size_t table;  // position in query FROM list
    size_t col;
};

Source resolve(const Catalog& cat, const Select& q, const ColumnRef& r) {
    Source s{0, 0};
    int n = 0;
    for (size_t t = 0; t < q.tables.size(); ++t) {
        if (!r.table.empty() && r.table != q.tables[t]) continue;
        const int c = cat.at(q.tables[t]).find_column(r.column);
        if (c >= 0) { s = {t, static_cast<size_t>(c)}; ++n; }
    }
    if (n != 1) throw std::runtime_error((n ? "ambiguous column " : "unknown column ") + r.column);
    return s;
}

struct AggState {
    std::vector<int64_t> v;
    std::vector<bool> seen;
};

void accumulate(AggState& st, size_t i, Agg agg, int64_t x) {
    switch (agg) {
        case Agg::Count: st.v[i] += 1; break;
        case Agg::Sum: st.v[i] += x; break;
        case Agg::Min: st.v[i] = st.seen[i] ? std::min(st.v[i], x) : x; break;
        case Agg::Max: st.v[i] = st.seen[i] ? std::max(st.v[i], x) : x; break;
        case Agg::None: st.v[i] = x; break;
    }
    st.seen[i] = true;
}

}  // namespace

Engine::Engine(EngineOptions opt)
    : opt_(opt), pool_(opt.threads ? opt.threads : std::max(1u, std::thread::hardware_concurrency())) {
    if (opt_.mode == FilterMode::Jit) jit_ = std::make_unique<Jit>();
}

std::string Engine::explain(const Catalog& cat, const Select& q) const { return optimize(cat, q).explain(); }

std::vector<uint32_t> Engine::scan(const Table& t, const ScanPlan& s) {
    std::vector<uint32_t> out;
    const auto& preds = s.predicates;
    if (s.index_predicate >= 0) {
        const auto& key = preds[static_cast<size_t>(s.index_predicate)];
        if (const auto* ids = t.lookup(key.col, key.value))
            for (uint32_t r : *ids) {
                bool ok = true;
                for (const auto& p : preds) ok = ok && matches(t.column(p.col)[r], p.op, p.value);
                if (ok) out.push_back(r);
            }
        return out;
    }
    const size_t rows = t.rows();
    if (preds.empty()) {
        out.resize(rows);
        for (size_t i = 0; i < rows; ++i) out[i] = static_cast<uint32_t>(i);
        return out;
    }
    const size_t morsels = (rows + opt_.morsel - 1) / opt_.morsel;
    std::vector<std::vector<uint32_t>> parts(morsels);
    std::vector<const int64_t*> cols;
    for (const auto& p : preds) cols.push_back(t.column(p.col).data());
    const FilterFn fn = (jit_ && morsels) ? jit_->compile(preds) : nullptr;

    auto work = [&](size_t m, unsigned) {
        const size_t lo = m * opt_.morsel, hi = std::min(rows, lo + opt_.morsel), n = hi - lo;
        auto& part = parts[m];
        part.resize(n);
        size_t k = 0;
        if (fn) {
            k = static_cast<size_t>(fn(cols.data(), static_cast<int64_t>(lo), static_cast<int64_t>(hi), part.data()));
        } else {
            std::vector<uint8_t> mask(n, 1);
            for (size_t i = 0; i < preds.size(); ++i) {
                if (opt_.mode == FilterMode::Scalar) simd::filter_and_scalar(cols[i] + lo, n, preds[i].op, preds[i].value, mask.data());
                else simd::filter_and(cols[i] + lo, n, preds[i].op, preds[i].value, mask.data());
            }
            for (size_t i = 0; i < n; ++i) {
                part[k] = static_cast<uint32_t>(lo + i);
                k += mask[i];
            }
        }
        part.resize(k);
    };
    // small inputs are not worth waking the pool
    if (morsels <= 1) { for (size_t m = 0; m < morsels; ++m) work(m, 0); }
    else pool_.parallel_for(morsels, work);
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

Result Engine::execute(const Catalog& cat, const Select& q) {
    const Plan plan = optimize(cat, q);
    const size_t width = q.tables.size();
    std::vector<const Table*> tables;
    for (const auto& name : q.tables) tables.push_back(&cat.at(name));

    // Intermediate result: flat array of row-id tuples, `width` ids per tuple.
    std::vector<uint32_t> tuples;
    for (uint32_t r : scan(*tables[plan.first], plan.scans[plan.first])) {
        const size_t at = tuples.size();
        tuples.resize(at + width, 0);
        tuples[at + plan.first] = r;
    }
    for (const auto& j : plan.joins) {
        std::unordered_multimap<int64_t, uint32_t> build;
        const auto& build_col = tables[j.scan]->column(j.right_col);
        for (uint32_t r : scan(*tables[j.scan], plan.scans[j.scan])) build.emplace(build_col[r], r);
        const auto& probe_col = tables[j.left_table]->column(j.left_col);
        std::vector<uint32_t> next;
        for (size_t at = 0; at < tuples.size(); at += width) {
            auto [lo, hi] = build.equal_range(probe_col[tuples[at + j.left_table]]);
            for (auto it = lo; it != hi; ++it) {
                const size_t o = next.size();
                next.insert(next.end(), tuples.begin() + static_cast<long>(at), tuples.begin() + static_cast<long>(at + width));
                next[o + j.scan] = it->second;
            }
        }
        tuples.swap(next);
    }
    const size_t n = tuples.size() / width;

    Result res;
    std::vector<SelectItem> items;
    for (const auto& it : q.items) {
        if (!it.star) { items.push_back(it); continue; }
        for (size_t t = 0; t < width; ++t)
            for (const auto& c : tables[t]->columns()) items.push_back({Agg::None, {q.tables[t], c}, false});
    }
    std::vector<Source> src;
    bool aggregated = false;
    for (const auto& it : items) {
        src.push_back(it.agg == Agg::Count ? Source{0, 0} : resolve(cat, q, it.col));
        aggregated = aggregated || it.agg != Agg::None;
        static const char* names[] = {"", "count", "sum", "min", "max"};
        res.columns.push_back(it.agg == Agg::None ? it.col.column
                                                  : std::string(names[static_cast<int>(it.agg)]) +
                                                        (it.agg == Agg::Count ? "" : "_" + it.col.column));
    }
    auto value = [&](size_t tuple, size_t item) {
        return tables[src[item].table]->column(src[item].col)[tuples[tuple * width + src[item].table]];
    };

    if (!aggregated && !q.group_by) {
        const size_t take = q.limit ? std::min<size_t>(n, *q.limit) : n;
        for (size_t i = 0; i < take; ++i) {
            std::vector<int64_t> row;
            for (size_t k = 0; k < items.size(); ++k) row.push_back(value(i, k));
            res.rows.push_back(std::move(row));
        }
        return res;
    }

    Source group{0, 0};
    if (q.group_by) group = resolve(cat, q, *q.group_by);
    for (size_t k = 0; k < items.size(); ++k)
        if (items[k].agg == Agg::None && !(q.group_by && src[k].table == group.table && src[k].col == group.col))
            throw std::runtime_error("non-aggregated column " + items[k].col.column + " must be the GROUP BY column");

    // Parallel partial aggregation, then a single-threaded merge.
    const size_t chunks = std::max<size_t>(1, (n + opt_.morsel - 1) / opt_.morsel);
    std::vector<std::map<int64_t, AggState>> partial(chunks);
    auto work = [&](size_t c, unsigned) {
        const size_t lo = c * opt_.morsel, hi = std::min(n, lo + opt_.morsel);
        if (lo >= hi) return;
        auto fresh_state = [&](AggState& st) {
            if (st.v.empty()) { st.v.assign(items.size(), 0); st.seen.assign(items.size(), false); }
        };
        if (!q.group_by) {  // one tight loop per aggregate, no per-row hashing
            auto& st = partial[c][0];
            fresh_state(st);
            for (size_t k = 0; k < items.size(); ++k) {
                const Agg a = items[k].agg;
                if (a == Agg::Count) {
                    st.v[k] = static_cast<int64_t>(hi - lo);
                } else {
                    const int64_t* col = tables[src[k].table]->column(src[k].col).data();
                    const uint32_t* ids = tuples.data() + src[k].table;
                    int64_t acc = col[ids[lo * width]];
                    for (size_t i = lo + 1; i < hi; ++i) {
                        const int64_t x = col[ids[i * width]];
                        acc = a == Agg::Sum ? acc + x : a == Agg::Min ? std::min(acc, x) : std::max(acc, x);
                    }
                    st.v[k] = acc;
                }
                st.seen[k] = true;
            }
            return;
        }
        for (size_t i = lo; i < hi; ++i) {
            const int64_t key = tables[group.table]->column(group.col)[tuples[i * width + group.table]];
            auto& st = partial[c][key];
            fresh_state(st);
            for (size_t k = 0; k < items.size(); ++k)
                accumulate(st, k, items[k].agg, items[k].agg == Agg::Count ? 0 : value(i, k));
        }
    };
    if (chunks == 1) work(0, 0);
    else pool_.parallel_for(chunks, work);

    std::map<int64_t, AggState> merged;
    for (auto& p : partial)
        for (auto& [key, st] : p) {
            auto [it, fresh] = merged.try_emplace(key, st);
            if (fresh) continue;
            for (size_t k = 0; k < items.size(); ++k) {
                if (!st.seen[k]) continue;
                const Agg a = items[k].agg;
                if (a == Agg::Count || a == Agg::Sum) it->second.v[k] += st.v[k];
                else accumulate(it->second, k, a, st.v[k]);
            }
        }
    if (!q.group_by && merged.empty()) merged[0] = {std::vector<int64_t>(items.size(), 0), std::vector<bool>(items.size(), false)};
    for (auto& [key, st] : merged) {
        if (q.limit && res.rows.size() >= *q.limit) break;
        res.rows.push_back(st.v);
    }
    return res;
}

}  // namespace ddb
