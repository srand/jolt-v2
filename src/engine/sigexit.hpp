// What the client does when SIGINT or SIGTERM arrives. While jolt build
// takes them as interrupts of its build (ENGINE-003), they go to it, and the
// build ends as it says. Otherwise the client gives back the slots of its
// jobserver (ENGINE-005) and restores the terminal (ENGINE-006), then ends
// by the signal as it would have.
#pragma once

#include <cstdint>
#include <functional>

namespace jolt::engine {

// Runs f, with the others added, when SIGINT or SIGTERM, if not ignored,
// arrives while no interrupt handler is set: one fiber runs them in the
// order they were added, then the signal ends the process. Returns an id
// for RemoveAtSignalExit.
std::uint64_t AtSignalExit(std::function<void()> f);
void RemoveAtSignalExit(std::uint64_t id);

// Until ClearInterruptHandler, each SIGINT or SIGTERM that isn't ignored
// calls f, on the fiber that receives the signals, instead of ending the
// process: jolt build's interrupts (ENGINE-003). f must not block. One
// handler at a time.
void SetInterruptHandler(std::function<void()> f);
void ClearInterruptHandler();

}  // namespace jolt::engine
