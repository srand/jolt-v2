// The memory functions Jolt's programs link in place of musl's on x86-64
// Linux (ADR-0016, src/mem/fast.cpp): each against a loop that does the
// same a byte at a time, at every size around the ones where they change
// how they copy, at different alignments, and with regions that overlap.
// On other platforms the same tests run against the C library's.
#include "mem/fast.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

// Through pointers the compiler can't see through: a call it knows is of
// memcpy with a size it knows is one it makes moves of itself.
void* (*volatile copy)(void*, const void*, std::size_t) = std::memcpy;
void* (*volatile move)(void*, const void*, std::size_t) = std::memmove;
int (*volatile compare)(const void*, const void*, std::size_t) = std::memcmp;

// A byte for each position, which no period of 2^k repeats.
unsigned char byteAt(std::size_t i, unsigned salt) { return static_cast<unsigned char>((i * 131 + (i >> 8) * 7 + salt) % 251); }

std::vector<std::size_t> sizes() {
    std::vector<std::size_t> out;
    for (std::size_t n = 0; n <= 300; ++n) out.push_back(n);
    for (std::size_t n : {511u, 512u, 513u, 1023u, 1024u, 2040u, 2047u, 2048u, 2049u, 2055u, 2056u, 4095u, 4096u, 4097u, 65535u, 65536u, 65543u, 1048579u}) {
        out.push_back(n);
    }
    return out;
}

int sign(int v) { return v < 0 ? -1 : v > 0 ? 1 : 0; }

}  // namespace

TEST(MemFast, TheProgramsFunctionsAreJoltsOnX8664Linux) {
#if defined(__x86_64__) && defined(__linux__)
    EXPECT_TRUE(jolt::mem::Fast());
#else
    EXPECT_FALSE(jolt::mem::Fast());
#endif
}

TEST(MemFast, MemcpyCopiesEverySizeAtEveryAlignmentAndNothingElse) {
    const std::size_t guard = 80;
    for (std::size_t n : sizes()) {
        const std::size_t step = n <= 300 ? 1 : 5;
        for (std::size_t so = 0; so < 16; so += step) {
            for (std::size_t to = 0; to < 16; to += step) {
                std::vector<unsigned char> src(so + n + guard), dst(guard + to + n + guard);
                for (std::size_t i = 0; i < src.size(); ++i) src[i] = byteAt(i, 3);
                for (std::size_t i = 0; i < dst.size(); ++i) dst[i] = byteAt(i, 97);
                unsigned char* d = dst.data() + guard + to;
                ASSERT_EQ(copy(d, src.data() + so, n), d);
                std::size_t wrong = 0;
                for (std::size_t i = 0; i < dst.size(); ++i) {
                    const bool in = i >= guard + to && i < guard + to + n;
                    wrong += dst[i] != (in ? byteAt(so + i - guard - to, 3) : byteAt(i, 97)) ? 1 : 0;
                }
                ASSERT_EQ(wrong, 0u) << "n=" << n << " from +" << so << " to +" << to;
            }
        }
    }
}

TEST(MemFast, MemmoveCopiesRegionsThatOverlapEitherWay) {
    const std::size_t room = 1100;  // more than the longest shift either way
    const std::ptrdiff_t shifts[] = {-1029, -129, -65, -64, -63, -33, -17, -16, -15, -9, -8, -7, -1, 0,
                                     1,     7,    8,   9,   15,  16,  17,  33,  63,  64, 65, 129, 1029};
    for (std::size_t n : sizes()) {
        if (n > 70000) continue;
        for (std::ptrdiff_t shift : shifts) {
            for (std::size_t so : {std::size_t(0), std::size_t(3)}) {
                std::vector<unsigned char> buf(room + so + n + room), want;
                for (std::size_t i = 0; i < buf.size(); ++i) buf[i] = byteAt(i, 11);
                want = buf;
                const std::size_t from = room + so, to = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(from) + shift);
                // What it has to be: the bytes as they were, at their new
                // place.
                for (std::size_t i = 0; i < n; ++i) want[to + i] = byteAt(from + i, 11);
                ASSERT_EQ(move(buf.data() + to, buf.data() + from, n), buf.data() + to);
                std::size_t wrong = 0;
                for (std::size_t i = 0; i < buf.size(); ++i) wrong += buf[i] != want[i] ? 1 : 0;
                ASSERT_EQ(wrong, 0u) << "n=" << n << " shift=" << shift << " from +" << so;
            }
        }
    }
}

TEST(MemFast, MemcmpTellsTheFirstByteThatDiffersAsUnsigned) {
    for (std::size_t n = 0; n <= 200; ++n) {
        for (std::size_t ao : {std::size_t(0), std::size_t(1), std::size_t(9)}) {
            for (std::size_t bo : {std::size_t(0), std::size_t(5)}) {
                std::vector<unsigned char> a(ao + n + 32), b(bo + n + 32);
                for (std::size_t i = 0; i < n + 32; ++i) a[ao + i] = b[bo + i] = byteAt(i, 5);
                // What follows the n bytes doesn't count.
                a[ao + n] = 1;
                b[bo + n] = 2;
                ASSERT_EQ(compare(a.data() + ao, b.data() + bo, n), 0) << n;
                for (std::size_t at = 0; at < n; ++at) {
                    const unsigned char was = a[ao + at];
                    // 0x80 against 0x7f: larger as an unsigned byte.
                    a[ao + at] = 0x80;
                    b[bo + at] = 0x7f;
                    // A later difference the other way doesn't count.
                    const bool later = at + 1 < n;
                    const unsigned char next = later ? a[ao + at + 1] : 0;
                    if (later) {
                        a[ao + at + 1] = 0;
                        b[bo + at + 1] = 0xff;
                    }
                    ASSERT_EQ(sign(compare(a.data() + ao, b.data() + bo, n)), 1) << "n=" << n << " at " << at;
                    ASSERT_EQ(sign(compare(b.data() + bo, a.data() + ao, n)), -1) << "n=" << n << " at " << at;
                    a[ao + at] = b[bo + at] = was;
                    if (later) a[ao + at + 1] = b[bo + at + 1] = next;
                }
            }
        }
    }
}

TEST(MemFast, MemcmpComparesLongRegions) {
    for (std::size_t n : {std::size_t(4096), std::size_t(65543)}) {
        std::vector<unsigned char> a(n), b(n);
        for (std::size_t i = 0; i < n; ++i) a[i] = b[i] = byteAt(i, 7);
        EXPECT_EQ(compare(a.data(), b.data(), n), 0);
        for (std::size_t at : {std::size_t(0), n / 2 + 3, n - 1}) {
            b[at] = static_cast<unsigned char>(a[at] + 1);
            EXPECT_EQ(sign(compare(a.data(), b.data(), n)), -1) << at;
            EXPECT_EQ(sign(compare(b.data(), a.data(), n)), 1) << at;
            b[at] = a[at];
        }
    }
}
