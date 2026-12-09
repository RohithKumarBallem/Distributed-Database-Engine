#pragma once
#include <cstddef>
#include <cstdint>

#include "ddb/sql.hpp"

namespace ddb::simd {

// mask[i] &= (data[i] <op> value). mask entries are 0 or 1.
void filter_and(const int64_t* data, size_t n, Op op, int64_t value, uint8_t* mask);
void filter_and_scalar(const int64_t* data, size_t n, Op op, int64_t value, uint8_t* mask);
int64_t sum(const int64_t* data, size_t n);
const char* backend();  // "neon", "avx2" or "scalar"

}  // namespace ddb::simd
