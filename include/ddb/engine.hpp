#pragma once
#include <memory>
#include <string>
#include <vector>

#include "ddb/jit.hpp"
#include "ddb/optimizer.hpp"
#include "ddb/threadpool.hpp"

namespace ddb {

enum class FilterMode { Scalar, Simd, Jit };

struct Result {
    std::vector<std::string> columns;
    std::vector<std::vector<int64_t>> rows;
};

struct EngineOptions {
    FilterMode mode = FilterMode::Simd;
    unsigned threads = 0;  // 0 = hardware concurrency
    size_t morsel = 16384;
};

class Engine {
public:
    explicit Engine(EngineOptions opt = {});
    Result execute(const Catalog& cat, const Select& q);
    std::string explain(const Catalog& cat, const Select& q) const;

private:
    std::vector<uint32_t> scan(const Table& t, const ScanPlan& s);
    EngineOptions opt_;
    ThreadPool pool_;
    std::unique_ptr<Jit> jit_;
};

}  // namespace ddb
