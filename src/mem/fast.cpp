// memcpy, memmove and memcmp for x86-64 Linux in place of musl's
// (ADR-0016), which copies with a byte loop up to alignment and then
// rep movsq whatever the size, and compares byte by byte: most of Jolt's
// copies and comparisons are of a few dozen bytes (names, paths, digests),
// where those cost several times what they need to. Small sizes use moves
// of fixed sizes that may overlap; large ones rep movsq, as musl does.
//
// They are the C library's functions for the whole program, musl's own
// code and the other libraries included: the linker takes these, defined
// in an archive it reads before libc.a, and never reads musl's.
#include "mem/fast.hpp"

#if defined(__x86_64__) && defined(__linux__)

#include <cstddef>
#include <cstdint>
#include <emmintrin.h>

// The compiler mustn't turn a loop here into a call of the function it is
// in.
#if defined(__GNUC__) && !defined(__clang__)
#define JOLT_MEM_NO_CALLS [[gnu::optimize("no-tree-loop-distribute-patterns")]]
#else
#define JOLT_MEM_NO_CALLS
#endif

namespace {

// Loads and stores at any address, without a call at any optimization
// level.
typedef std::uint64_t u64 __attribute__((may_alias, aligned(1)));
typedef std::uint32_t u32 __attribute__((may_alias, aligned(1)));

inline __m128i load(const void* p) { return _mm_loadu_si128(static_cast<const __m128i*>(p)); }
inline void store(void* p, __m128i v) { _mm_storeu_si128(static_cast<__m128i*>(p), v); }

// n <= 64, and the regions may overlap: everything is loaded before
// anything is stored.
inline void copyUpTo64(char* d, const char* s, std::size_t n) {
    if (n >= 16) {
        if (n > 32) {
            const __m128i a = load(s), b = load(s + 16), c = load(s + n - 32), e = load(s + n - 16);
            store(d, a);
            store(d + 16, b);
            store(d + n - 32, c);
            store(d + n - 16, e);
            return;
        }
        const __m128i a = load(s), b = load(s + n - 16);
        store(d, a);
        store(d + n - 16, b);
        return;
    }
    if (n >= 8) {
        const std::uint64_t a = *reinterpret_cast<const u64*>(s), b = *reinterpret_cast<const u64*>(s + n - 8);
        *reinterpret_cast<u64*>(d) = a;
        *reinterpret_cast<u64*>(d + n - 8) = b;
        return;
    }
    if (n >= 4) {
        const std::uint32_t a = *reinterpret_cast<const u32*>(s), b = *reinterpret_cast<const u32*>(s + n - 4);
        *reinterpret_cast<u32*>(d) = a;
        *reinterpret_cast<u32*>(d + n - 4) = b;
        return;
    }
    if (n > 0) {
        const char a = s[0], b = s[n / 2], c = s[n - 1];
        d[0] = a;
        d[n / 2] = b;
        d[n - 1] = c;
    }
}

// n > 64, to lower addresses or apart: 64 bytes at a time from the start,
// each block loaded before it is stored. The last 64 bytes are loaded
// first and stored last: the loop's stores don't reach past them.
inline void copyForward(char* d, const char* s, std::size_t n) {
    const __m128i t0 = load(s + n - 64), t1 = load(s + n - 48), t2 = load(s + n - 32), t3 = load(s + n - 16);
    char* const dend = d + n;
    for (std::size_t k = 0; k + 64 < n; k += 64) {
        const __m128i a = load(s + k), b = load(s + k + 16), c = load(s + k + 32), e = load(s + k + 48);
        store(d + k, a);
        store(d + k + 16, b);
        store(d + k + 32, c);
        store(d + k + 48, e);
    }
    store(dend - 64, t0);
    store(dend - 48, t1);
    store(dend - 32, t2);
    store(dend - 16, t3);
}

// How long a copy is before rep movsq, whose start costs more than a few
// dozen moves, is the faster one.
constexpr std::size_t stringMoves = 2048;

}  // namespace

extern "C" {

JOLT_MEM_NO_CALLS void* memcpy(void* dst, const void* src, std::size_t n) {
    char* d = static_cast<char*>(dst);
    const char* s = static_cast<const char*>(src);
    if (n <= 64) {
        copyUpTo64(d, s, n);
        return dst;
    }
    if (n < stringMoves) {
        copyForward(d, s, n);
        return dst;
    }
    // Eight bytes at a time; the last eight, which that may not reach,
    // apart.
    const std::uint64_t last = *reinterpret_cast<const u64*>(s + n - 8);
    char* const dend = d + n;
    std::size_t words = n >> 3;
    __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(words) : : "memory");
    *reinterpret_cast<u64*>(dend - 8) = last;
    return dst;
}

JOLT_MEM_NO_CALLS void* memmove(void* dst, const void* src, std::size_t n) {
    char* d = static_cast<char*>(dst);
    const char* s = static_cast<const char*>(src);
    if (n <= 64) {
        copyUpTo64(d, s, n);
        return dst;
    }
    if (d + n <= s || d >= s + n) return memcpy(dst, src, n);
    if (d <= s) {
        copyForward(d, s, n);
        return dst;
    }
    // Overlapping, to higher addresses: from the end; the first 64 bytes
    // are loaded first and stored last.
    const __m128i h0 = load(s), h1 = load(s + 16), h2 = load(s + 32), h3 = load(s + 48);
    for (std::size_t k = n; k > 64; k -= 64) {
        const __m128i a = load(s + k - 64), b = load(s + k - 48), c = load(s + k - 32), e = load(s + k - 16);
        store(d + k - 64, a);
        store(d + k - 48, b);
        store(d + k - 32, c);
        store(d + k - 16, e);
    }
    store(d, h0);
    store(d + 16, h1);
    store(d + 32, h2);
    store(d + 48, h3);
    return dst;
}

JOLT_MEM_NO_CALLS int memcmp(const void* a, const void* b, std::size_t n) {
    const unsigned char* x = static_cast<const unsigned char*>(a);
    const unsigned char* y = static_cast<const unsigned char*>(b);
    std::size_t k = 0;
    for (; k + 16 <= n; k += 16) {
        const unsigned same = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(load(x + k), load(y + k))));
        if (same != 0xffff) {
            const unsigned at = static_cast<unsigned>(__builtin_ctz(~same));
            return static_cast<int>(x[k + at]) - static_cast<int>(y[k + at]);
        }
    }
    if (k + 8 <= n) {
        // The first byte that differs is the most significant once the
        // bytes are turned around.
        const std::uint64_t p = *reinterpret_cast<const u64*>(x + k), q = *reinterpret_cast<const u64*>(y + k);
        if (p != q) return __builtin_bswap64(p) < __builtin_bswap64(q) ? -1 : 1;
        k += 8;
    }
    for (; k < n; ++k) {
        if (x[k] != y[k]) return static_cast<int>(x[k]) - static_cast<int>(y[k]);
    }
    return 0;
}

}  // extern "C"

namespace jolt::mem {
bool Fast() { return true; }
}  // namespace jolt::mem

#else

namespace jolt::mem {
bool Fast() { return false; }
}  // namespace jolt::mem

#endif
