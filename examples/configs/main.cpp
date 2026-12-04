#include <iostream>

int main() {
#if defined(__OPTIMIZE__)
    const char* optimized = "optimized";
#else
    const char* optimized = "not optimized";
#endif
    std::cout << APP_MODE << " build by gcc " << __VERSION__ << ", " << optimized << "\n";
    return 0;
}
