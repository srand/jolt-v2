#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How pack_size packs: "deflate (zlib <version>)" or "stored". */
const char* pack_method(void);

/* The size of the n bytes of data when packed, or 0 on failure. */
size_t pack_size(const char* data, size_t n);

/* The percentage that packing saves of the n bytes of data. */
int pack_saved(const char* data, size_t n);

#ifdef __cplusplus
}
#endif
