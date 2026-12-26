#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One thing the build found out about the target. */
struct platform_fact {
    const char* name;
    const char* value;
};

/* What the build found out, ended by a fact without a name. */
const struct platform_fact* platform_facts(void);

/* How this target waits for file descriptors: epoll, kqueue or poll. */
const char* platform_poller(void);

/* Copies src into dst[n], always ending it; the length of src. */
size_t platform_copy(char* dst, const char* src, size_t n);

#ifdef __cplusplus
}
#endif
