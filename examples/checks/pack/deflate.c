/* Compiled where the checks of jolt.build found zlib. */
#include "pack/pack.h"

#include <stdlib.h>
#include <zlib.h>

const char* pack_method(void) { return "deflate (zlib " ZLIB_VERSION ")"; }

size_t pack_size(const char* data, size_t n) {
    uLongf size = compressBound((uLong)n);
    Bytef* out = malloc(size);
    if (!out) return 0;
    int rc = compress2(out, &size, (const Bytef*)data, (uLong)n, Z_BEST_COMPRESSION);
    free(out);
    return rc == Z_OK ? (size_t)size : 0;
}
