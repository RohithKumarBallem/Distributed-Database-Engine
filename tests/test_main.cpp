#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>

#include "ddb/cluster.hpp"
#include "ddb/simd.hpp"

using namespace ddb;

static int checks = 0, failures = 0;
#define CHECK(x)                                                              \
    do {                                                                      \
        ++checks;                                                             \
        if (!(x)) { ++failures; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #x); } \
    } while (0)
#define CHECK_THROWS(x)                      \
    do {                                     \
        bool threw = false;                  \
        try { x; } catch (const std::exception&) { threw = true; } \
        CHECK(threw);                        \
    } while (0)

static std::string tmpdir(const char* tag) {
    auto p = std::filesystem::temp_directory_path() / ("ddb-" + std::string(tag) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p.string();
}

static Catalog sample(size_t orders) {
    Catalog cat;
    Table c("customers", {"cid", "region"}), o("orders", {"oid", "cust", "amount", "status"}), r("regions", {"rid", "zone"});
    std::mt19937_64 rng(7);
    for (int i = 0; i < 200; ++i) c.append({i, i % 5});
    for (int i = 0; i < 5; ++i) r.append({i, i % 2});
    for (size_t i = 0; i < orders; ++i)
        o.append({static_cast<int64_t>(i), static_cast<int64_t>(rng() % 200), static_cast<int64_t>(rng() % 1000), static_cast<int64_t>(rng() % 3)});
    o.create_index("oid");
    c.analyze(); o.analyze(); r.analyze();
    cat["customers"] = std::move(c);
    cat["orders"] = std::move(o);
    cat["regions"] = std::move(r);
    return cat;
}

static void test_parser() {
    auto s = parse("SELECT region, SUM(amount), COUNT(*) FROM orders JOIN customers ON orders.cust = customers.cid "
                   "WHERE amount >= 10 AND status != 2 GROUP BY region LIMIT 3;");
    CHECK(s.select && s.select->tables.size() == 2 && s.select->where.size() == 2 && *s.select->limit == 3);
    CHECK(parse("insert into t values (1, -2, 3)").insert->values[1] == -2);
    CHECK_THROWS(parse("DELETE FROM t"));
    CHECK_THROWS(parse("SELECT * FROM t WHERE a = "));
    CHECK_THROWS(parse("SELECT * FROM t extra"));
}

static void test_optimizer() {
    auto cat = sample(50000);
    auto point = optimize(cat, *parse("SELECT amount FROM orders WHERE oid = 42").select);
    CHECK(point.scans[0].index_predicate == 0);
    auto range = optimize(cat, *parse("SELECT amount FROM orders WHERE oid > 42").select);
    CHECK(range.scans[0].index_predicate == -1);
    // most selective predicate is ordered first
    auto ordered = optimize(cat, *parse("SELECT oid FROM orders WHERE status != 1 AND amount = 5").select);
    CHECK(ordered.scans[0].predicates[0].op == Op::Eq);
    // join search keeps the large table out of the hash-build side
    auto join = optimize(cat, *parse("SELECT COUNT(*) FROM orders JOIN customers ON cust = cid JOIN regions ON region = rid").select);
    CHECK(join.joins.size() == 2);
    CHECK(join.first == 0);
    CHECK(join.explain().find("hash join") != std::string::npos);
    CHECK_THROWS(optimize(cat, *parse("SELECT nope FROM orders WHERE nope = 1").select));
    CHECK_THROWS(optimize(cat, *parse("SELECT COUNT(*) FROM orders JOIN customers ON cust = cid JOIN regions ON cust = cid").select));
}

static void test_simd() {
    std::mt19937_64 rng(1);
    for (size_t n : {0u, 1u, 7u, 8u, 9u, 63u, 1000u}) {
        std::vector<int64_t> d(n);
        for (auto& v : d) v = static_cast<int64_t>(rng() % 11) - 5;
        for (Op op : {Op::Eq, Op::Ne, Op::Lt, Op::Le, Op::Gt, Op::Ge}) {
            std::vector<uint8_t> a(n, 1), b(n, 1);
            simd::filter_and(d.data(), n, op, 1, a.data());
            simd::filter_and_scalar(d.data(), n, op, 1, b.data());
            CHECK(a == b);
        }
        int64_t want = 0;
        for (auto v : d) want += v;
        CHECK(simd::sum(d.data(), n) == want);
    }
}

static void test_engine_modes_agree() {
    auto cat = sample(120000);
    const char* queries[] = {
        "SELECT COUNT(*), SUM(amount), MIN(amount), MAX(amount) FROM orders WHERE amount >= 100 AND amount < 900 AND status = 1",
        "SELECT status, COUNT(*), SUM(amount) FROM orders WHERE cust < 50 GROUP BY status",
        "SELECT region, SUM(amount) FROM orders JOIN customers ON cust = cid WHERE status = 0 GROUP BY region",
        "SELECT oid, amount FROM orders WHERE amount = 999 LIMIT 20",
        "SELECT * FROM orders WHERE oid = 12345",
        "SELECT COUNT(*) FROM orders WHERE amount < 0",
    };
    Engine scalar({FilterMode::Scalar, 1, 4096}), simd_mt({FilterMode::Simd, 4, 4096}), jit({FilterMode::Jit, 4, 4096});
    for (const char* sql : queries) {
        const auto q = *parse(sql).select;
        const auto a = scalar.execute(cat, q), b = simd_mt.execute(cat, q), c = jit.execute(cat, q);
        CHECK(a.rows == b.rows);
        CHECK(a.rows == c.rows);
    }
    // brute-force oracle
    const auto& o = cat.at("orders");
    int64_t count = 0, sum = 0;
    for (size_t i = 0; i < o.rows(); ++i)
        if (o.column(2)[i] > 500 && o.column(3)[i] != 2) { ++count; sum += o.column(2)[i]; }
    const auto got = jit.execute(cat, *parse("SELECT COUNT(*), SUM(amount) FROM orders WHERE amount > 500 AND status != 2").select);
    CHECK(got.rows[0][0] == count && got.rows[0][1] == sum);
}

static void test_wal_recovers_from_torn_write() {
    const auto dir = tmpdir("wal");
    const auto path = dir + "/log";
    { Wal w(path); w.append("one"); w.append("two"); }
    std::ofstream(path, std::ios::app | std::ios::binary) << "\x09\x00\x00garbage";
    Wal w(path);
    CHECK((w.replay() == std::vector<std::string>{"one", "two"}));
    w.append("three");
    CHECK(w.replay().size() == 3);
    std::filesystem::remove_all(dir);
}

static void test_raft_failover_and_partition() {
    const auto dir = tmpdir("raft");
    std::vector<std::vector<std::string>> applied(3);
    raft::Group g(3, dir, [&](int r) -> raft::Node::Apply {
        applied[static_cast<size_t>(r)].clear();
        return [&applied, r](const std::string& c) { applied[static_cast<size_t>(r)].push_back(c); };
    }, 99);
    CHECK(g.propose("a"));
    const int first = g.leader();
    CHECK(first >= 0);
    g.crash(first);
    CHECK(g.propose("b"));  // a new leader takes over
    CHECK(g.leader() != first && g.leader() >= 0);
    g.restart(first);
    g.step(100);
    CHECK((applied[static_cast<size_t>(first)] == std::vector<std::string>{"a", "b"}));
    // an isolated leader cannot commit; the majority side moves on
    const int old = g.leader();
    g.isolate(old, true);
    CHECK(g.propose("c"));
    g.isolate(old, false);
    g.step(100);
    for (int r = 0; r < 3; ++r) CHECK((applied[static_cast<size_t>(r)] == std::vector<std::string>{"a", "b", "c"}));
    // without a majority nothing commits
    g.crash(0); g.crash(1);
    CHECK(!g.propose("d", 100));
    std::filesystem::remove_all(dir);
}

static void test_cluster() {
    const auto dir = tmpdir("cluster");
    {
        Cluster c(dir, 3, 3);
        c.create_table("kv", {"k", "v", "grp"}, "k");
        Catalog single;
        single["kv"] = Table("kv", {"k", "v", "grp"});
        for (int i = 0; i < 90; ++i) {
            c.execute("INSERT INTO kv VALUES (" + std::to_string(i) + ", " + std::to_string(i * 3 % 50) + ", " + std::to_string(i % 4) + ")");
            single["kv"].append({i, i * 3 % 50, i % 4});
        }
        Engine e;
        for (const char* sql : {"SELECT COUNT(*), SUM(v), MIN(v), MAX(v) FROM kv", "SELECT grp, COUNT(*), MAX(v) FROM kv GROUP BY grp",
                                "SELECT COUNT(*) FROM kv WHERE v > 25"}) {
            CHECK(c.execute(sql).rows == e.execute(single, *parse(sql).select).rows);
        }
        CHECK(c.execute("SELECT v FROM kv WHERE k = 17").rows.size() == 1);
        CHECK_THROWS(c.execute("INSERT INTO kv VALUES (1)"));
        // lose one replica per shard: still available
        for (int s = 0; s < c.shards(); ++s) c.shard(s).crash(c.shard(s).leader());
        c.execute("INSERT INTO kv VALUES (1000, 1, 1)");
        CHECK(c.execute("SELECT COUNT(*) FROM kv").rows[0][0] == 91);
    }
    {  // full restart: data comes back from the logs
        Cluster c(dir, 3, 3);
        for (int s = 0; s < c.shards(); ++s) c.shard(s).step(100);
        CHECK(c.execute("SELECT COUNT(*) FROM kv").rows[0][0] == 91);
    }
    std::filesystem::remove_all(dir);
}

int main() {
    test_parser();
    test_optimizer();
    test_simd();
    test_engine_modes_agree();
    test_wal_recovers_from_torn_write();
    test_raft_failover_and_partition();
    test_cluster();
    std::printf("%d checks, %d failures (simd backend: %s)\n", checks, failures, simd::backend());
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
