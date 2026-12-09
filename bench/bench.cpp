// Compares filter execution modes and thread counts, and measures indexed point reads.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>

#include "ddb/engine.hpp"
#include "ddb/simd.hpp"

using namespace ddb;
using Clock = std::chrono::steady_clock;

template <typename F>
static double ms(F&& f, int reps) {
    const auto t0 = Clock::now();
    for (int i = 0; i < reps; ++i) f();
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / reps;
}

int main(int argc, char** argv) {
    const size_t rows = argc > 1 ? std::stoull(argv[1]) : 4000000;
    Catalog cat;
    Table t("t", {"id", "a", "b", "c"});
    std::mt19937_64 rng(3);
    for (size_t i = 0; i < rows; ++i)
        t.append({static_cast<int64_t>(i), static_cast<int64_t>(rng() % 1000), static_cast<int64_t>(rng() % 1000), static_cast<int64_t>(rng() % 10)});
    t.create_index("id");
    t.analyze();
    cat["t"] = std::move(t);

    const auto q = *parse("SELECT COUNT(*), SUM(b) FROM t WHERE a > 100 AND a < 600 AND b > 500 AND c != 3").select;
    std::printf("rows=%zu simd=%s\n", rows, simd::backend());
    const struct { const char* name; FilterMode mode; } modes[] = {{"scalar", FilterMode::Scalar}, {"simd", FilterMode::Simd}, {"llvm-jit", FilterMode::Jit}};
    for (unsigned threads : {1u, 4u, 8u})
        for (const auto& m : modes) {
            Engine e({m.mode, threads, 16384});
            e.execute(cat, q);  // warm up (and compile)
            std::printf("filter+aggregate  %-8s threads=%u  %.2f ms\n", m.name, threads, ms([&] { e.execute(cat, q); }, 15));
        }
    // the filter kernels on their own (no materialisation or aggregation)
    {
        const auto& tab = cat.at("t");
        std::vector<uint8_t> mask(tab.rows());
        auto kernel = [&](bool vector_unit) {
            std::fill(mask.begin(), mask.end(), uint8_t{1});
            for (size_t col : {1u, 2u}) {
                if (vector_unit) simd::filter_and(tab.column(col).data(), tab.rows(), Op::Gt, 500, mask.data());
                else simd::filter_and_scalar(tab.column(col).data(), tab.rows(), Op::Gt, 500, mask.data());
            }
        };
        std::printf("filter kernel only  scalar %.2f ms\n", ms([&] { kernel(false); }, 15));
        std::printf("filter kernel only  simd   %.2f ms\n", ms([&] { kernel(true); }, 15));
    }
    Engine e({FilterMode::Simd, 1, 16384});
    std::vector<Select> points;
    for (int i = 0; i < 1000; ++i)
        points.push_back(*parse("SELECT a FROM t WHERE id = " + std::to_string(rng() % rows)).select);
    const double per_batch = ms([&] { for (const auto& p : points) e.execute(cat, p); }, 20);
    std::printf("indexed point reads (single thread, includes planning): %.0f ops/s\n", 1000.0 / (per_batch / 1000.0));
}
