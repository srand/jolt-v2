#include <iostream>

int main() {
#if defined(__OPTIMIZE__)
    const char* optimized = "optimized";
#else
    const char* optimized = "not optimized";
#endif
#if defined(__clang__)
    const char* compiler = "clang " __clang_version__;
#else
    const char* compiler = "gcc " __VERSION__;
#endif
    std::cout << APP_MODE << " build by " << compiler << ", " << optimized << "\n";
    return 0;
}
