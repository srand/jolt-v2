#include <cstdio>

#include "app/version.h"

int main() {
    std::printf("app %s (%d)\n", VERSION, VERSION_NUMBER);
#ifdef HAVE_FAST
    std::puts("feature: fast");
#endif
#ifdef HAVE_SMALL
    std::puts("feature: small");
#endif
    std::printf("built by %s\n", BUILT_BY);
}
