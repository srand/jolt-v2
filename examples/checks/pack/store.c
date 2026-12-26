/* Compiled where the checks of jolt.build found no zlib. */
#include "pack/pack.h"

const char* pack_method(void) { return "stored"; }

size_t pack_size(const char* data, size_t n) {
    (void)data;
    return n;
}
