#include "pack/pack.h"
#include "platform/platform.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef HAVE_STD_EXPECTED
#include <expected>

static std::expected<int, const char*> half(int n) {
    if (n % 2) return std::unexpected("odd");
    return n / 2;
}
#endif

static std::atomic<std::uint64_t> lines;

static void line(const char* name, const char* value) {
    std::printf("%-22s %s\n", name, value);
    lines.fetch_add(1);
}

int main() {
    for (const platform_fact* f = platform_facts(); f->name; ++f) line(f->name, f->value);
    line("poller", platform_poller());

    char copy[8];
    std::size_t length = platform_copy(copy, "truncated here", sizeof copy);
    char text[64];
    std::snprintf(text, sizeof text, "\"%s\" of %zu characters", copy, length);
    line("platform_copy", text);

    static const char sample[] = "a check is a question that a recipe asks the toolchain; "
                                 "a check is a question that a recipe asks the toolchain";
    std::snprintf(text, sizeof text, "%s, saves %d%%", pack_method(), pack_saved(sample, std::strlen(sample)));
    line("pack", text);

#ifdef HAVE_STD_EXPECTED
    std::snprintf(text, sizeof text, "C++%ld with std::expected: half(42) = %d", __cplusplus / 100 % 100, half(42).value_or(0));
#else
    std::snprintf(text, sizeof text, "C++%ld without std::expected", __cplusplus / 100 % 100);
#endif
    line("language", text);

    std::printf("%llu lines\n", static_cast<unsigned long long>(lines.load()));
}
