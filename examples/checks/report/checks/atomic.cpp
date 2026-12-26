// The source of a check (cxx.links): does a program with 64-bit atomics
// link without libatomic?
#include <atomic>
#include <cstdint>

std::atomic<std::uint64_t> counter;

int main() { return static_cast<int>(counter.fetch_add(1)); }
