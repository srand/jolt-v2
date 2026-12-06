// What the client does when SIGINT or SIGTERM ends it: give back the slots
// of its jobserver (ENGINE-005) and restore the terminal (ENGINE-006), then
// end by the signal as it would have.
#pragma once

#include <cstdint>
#include <functional>

namespace jolt::engine {

// Runs f, with the others added, when SIGINT or SIGTERM, if not ignored,
// arrives: one fiber runs them in the order they were added, then the
// signal ends the process. Returns an id for RemoveAtSignalExit.
std::uint64_t AtSignalExit(std::function<void()> f);
void RemoveAtSignalExit(std::uint64_t id);

}  // namespace jolt::engine
