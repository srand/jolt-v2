#include "pack/pack.h"

int pack_saved(const char* data, size_t n) {
    size_t packed = pack_size(data, n);
    if (n == 0 || packed == 0 || packed > n) return 0;
    return (int)(100 - packed * 100 / n);
}
