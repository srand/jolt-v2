// How far a job's download or upload got, for its transfer line on a
// terminal (ENGINE-006 rule 26).
#pragma once

#include <cstdint>

namespace jolt::download {

// Told the bytes a job's transfer moves as they move. Its calls may come
// from several fibers at once.
class Progress {
public:
    virtual ~Progress() = default;
    // n more bytes moved; negative when an attempt starts over, giving back
    // the bytes it had moved.
    virtual void Add(std::int64_t n) = 0;
    // The transfer's total, in bytes, once it is known.
    virtual void SetTotal(std::int64_t n) = 0;
};

}  // namespace jolt::download
