// The source of a check (cxx.compiles): do the compiler and its library
// have std::expected?
#include <expected>

std::expected<int, const char*> half(int n) {
    if (n % 2) return std::unexpected("odd");
    return n / 2;
}
