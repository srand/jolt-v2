/* config.h is written by the build (rule.cxx.config) from the answers of
   the checks in jolt.build. */
#include "config.h"

#include "platform/platform.h"

#include <string.h>

#define TEXT_(x) #x
#define TEXT(x) TEXT_(x)
#define YESNO(x) ((x) ? "yes" : "no")

/* The macros of defines are tested with #ifdef. */
#ifdef HAVE_NET_IF_H
#define NET_IF "yes"
#else
#define NET_IF "no"
#endif

#ifdef HAVE_PIPE2
#define PIPE2 "yes"
#else
#define PIPE2 "no"
#endif

#ifdef HAVE_ARC4RANDOM
#define ARC4RANDOM "yes"
#else
#define ARC4RANDOM "no"
#endif

#if SIZEOF_LONG == 8
#define LONG_MODEL "long is 64 bits"
#else
#define LONG_MODEL "long is 32 bits"
#endif

/* The macros of defines01 are 0 or 1, and those of values are numbers. */
static const struct platform_fact facts[] = {
    {"net/if.h", NET_IF},
    {"pipe2", PIPE2},
    {"arc4random", ARC4RANDOM},
    {"O_CLOEXEC", YESNO(HAVE_O_CLOEXEC)},
    {"__int128", YESNO(HAVE_INT128)},
    {"struct stat.st_mtim", YESNO(HAVE_STRUCT_STAT_ST_MTIM)},
    {"_Thread_local", YESNO(HAVE_THREAD_LOCAL)},
    {"byte order", PLATFORM_BYTE_ORDER},
    {"sizeof(long)", TEXT(SIZEOF_LONG) " (" LONG_MODEL ")"},
    {"sizeof(wchar_t)", TEXT(SIZEOF_WCHAR_T)},
    {"alignof(max_align_t)", TEXT(ALIGNOF_MAX_ALIGN_T)},
    {0, 0},
};

const struct platform_fact* platform_facts(void) { return facts; }

const char* platform_poller(void) {
#if defined(HAVE_SYS_EPOLL_H)
    return "epoll";
#elif defined(HAVE_SYS_EVENT_H)
    return "kqueue";
#else
    return "poll";
#endif
}

size_t platform_copy(char* dst, const char* src, size_t n) {
#ifdef HAVE_STRLCPY
    return strlcpy(dst, src, n);
#else
    size_t len = strlen(src);
    if (n > 0) {
        size_t m = len < n - 1 ? len : n - 1;
        memcpy(dst, src, m);
        dst[m] = 0;
    }
    return len;
#endif
}
