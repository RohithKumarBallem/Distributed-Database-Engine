#include "ddb/simd.hpp"

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <immintrin.h>
#endif

namespace ddb::simd {
namespace {

template <Op O>
inline bool cmp(int64_t a, int64_t b) {
    if constexpr (O == Op::Eq) return a == b;
    if constexpr (O == Op::Ne) return a != b;
    if constexpr (O == Op::Lt) return a < b;
    if constexpr (O == Op::Le) return a <= b;
    if constexpr (O == Op::Gt) return a > b;
    if constexpr (O == Op::Ge) return a >= b;
}

template <Op O>
void scalar_kernel(const int64_t* d, size_t n, int64_t v, uint8_t* m) {
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)  // keep an honest scalar baseline
#endif
    for (size_t i = 0; i < n; ++i) m[i] &= static_cast<uint8_t>(cmp<O>(d[i], v));
}

#if defined(__aarch64__)
template <Op O>
inline uint64x2_t vcmp(int64x2_t a, int64x2_t b) {
    if constexpr (O == Op::Eq || O == Op::Ne) return vceqq_s64(a, b);
    if constexpr (O == Op::Lt) return vcltq_s64(a, b);
    if constexpr (O == Op::Le) return vcleq_s64(a, b);
    if constexpr (O == Op::Gt) return vcgtq_s64(a, b);
    if constexpr (O == Op::Ge) return vcgeq_s64(a, b);
}

template <Op O>
void simd_kernel(const int64_t* d, size_t n, int64_t v, uint8_t* m) {
    const int64x2_t vv = vdupq_n_s64(v);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {  // 8 values -> 8 mask bytes per iteration
        const uint32x4_t lo = vcombine_u32(vmovn_u64(vcmp<O>(vld1q_s64(d + i), vv)), vmovn_u64(vcmp<O>(vld1q_s64(d + i + 2), vv)));
        const uint32x4_t hi = vcombine_u32(vmovn_u64(vcmp<O>(vld1q_s64(d + i + 4), vv)), vmovn_u64(vcmp<O>(vld1q_s64(d + i + 6), vv)));
        uint8x8_t bytes = vmovn_u16(vcombine_u16(vmovn_u32(lo), vmovn_u32(hi)));
        if constexpr (O == Op::Ne) bytes = vmvn_u8(bytes);
        bytes = vand_u8(bytes, vdup_n_u8(1));
        vst1_u8(m + i, vand_u8(vld1_u8(m + i), bytes));
    }
    scalar_kernel<O>(d + i, n - i, v, m + i);
}
#elif defined(__x86_64__)
template <Op O>
__attribute__((target("avx2"))) void avx2_kernel(const int64_t* d, size_t n, int64_t v, uint8_t* m) {
    const __m256i vv = _mm256_set1_epi64x(v);
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + i));
        __m256i r;
        if constexpr (O == Op::Eq || O == Op::Ne) r = _mm256_cmpeq_epi64(x, vv);
        else if constexpr (O == Op::Gt || O == Op::Le) r = _mm256_cmpgt_epi64(x, vv);
        else r = _mm256_cmpgt_epi64(vv, x);  // Lt, Ge
        int bits = _mm256_movemask_pd(_mm256_castsi256_pd(r));
        if constexpr (O == Op::Ne || O == Op::Le || O == Op::Ge) bits = ~bits;
        for (int k = 0; k < 4; ++k) m[i + k] &= static_cast<uint8_t>((bits >> k) & 1);
    }
    scalar_kernel<O>(d + i, n - i, v, m + i);
}
template <Op O>
void simd_kernel(const int64_t* d, size_t n, int64_t v, uint8_t* m) {
    static const bool has = __builtin_cpu_supports("avx2");
    has ? avx2_kernel<O>(d, n, v, m) : scalar_kernel<O>(d, n, v, m);
}
#else
template <Op O>
void simd_kernel(const int64_t* d, size_t n, int64_t v, uint8_t* m) { scalar_kernel<O>(d, n, v, m); }
#endif

}  // namespace

#define DDB_DISPATCH(kernel)                          \
    switch (op) {                                     \
        case Op::Eq: kernel<Op::Eq>(d, n, v, m); break; \
        case Op::Ne: kernel<Op::Ne>(d, n, v, m); break; \
        case Op::Lt: kernel<Op::Lt>(d, n, v, m); break; \
        case Op::Le: kernel<Op::Le>(d, n, v, m); break; \
        case Op::Gt: kernel<Op::Gt>(d, n, v, m); break; \
        case Op::Ge: kernel<Op::Ge>(d, n, v, m); break; \
    }

void filter_and(const int64_t* d, size_t n, Op op, int64_t v, uint8_t* m) { DDB_DISPATCH(simd_kernel) }
void filter_and_scalar(const int64_t* d, size_t n, Op op, int64_t v, uint8_t* m) { DDB_DISPATCH(scalar_kernel) }

int64_t sum(const int64_t* d, size_t n) {
    size_t i = 0;
    int64_t total = 0;
#if defined(__aarch64__)
    int64x2_t a = vdupq_n_s64(0), b = vdupq_n_s64(0);
    for (; i + 4 <= n; i += 4) {
        a = vaddq_s64(a, vld1q_s64(d + i));
        b = vaddq_s64(b, vld1q_s64(d + i + 2));
    }
    total = vaddvq_s64(vaddq_s64(a, b));
#endif
    for (; i < n; ++i) total += d[i];
    return total;
}

const char* backend() {
#if defined(__aarch64__)
    return "neon";
#elif defined(__x86_64__)
    return __builtin_cpu_supports("avx2") ? "avx2" : "scalar";
#else
    return "scalar";
#endif
}

}  // namespace ddb::simd
