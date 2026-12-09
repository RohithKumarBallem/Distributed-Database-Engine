#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ddb/optimizer.hpp"

namespace ddb {

// Compiled filter: writes the row ids in [begin, end) that satisfy every predicate
// into `out` and returns how many. cols[i] is the column of predicate i.
using FilterFn = int64_t (*)(const int64_t* const* cols, int64_t begin, int64_t end, uint32_t* out);

// LLVM ORC JIT with a cache of compiled predicate pipelines. Thread safe.
class Jit {
public:
    Jit();
    ~Jit();
    FilterFn compile(const std::vector<BoundPredicate>& preds);
    size_t cached() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ddb
