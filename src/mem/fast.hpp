// memcpy, memmove and memcmp for x86-64 Linux, which Jolt's programs link
// in place of musl's (ADR-0016).
#pragma once

namespace jolt::mem {

// Whether fast.cpp defines this program's memcpy, memmove and memcmp: on
// x86-64 Linux. A program that calls it links them, whatever the order of
// its archives; with the C library's as well, it wouldn't link.
bool Fast();

}  // namespace jolt::mem
