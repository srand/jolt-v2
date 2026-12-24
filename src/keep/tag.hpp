// The annotation for a member that a kept record leaves out (ADR-0025):
// state of one build, or something a later build makes again. A member of
// a type that can't be written (a function, a plain pointer) must carry it.
#pragma once

namespace jolt::keep {

struct Skip {
    bool operator==(const Skip&) const = default;
};
inline constexpr Skip skip{};

// The annotation for a list that differs in a value or two from the same
// member of the record before it, as the command of one job of a task
// instance from that of another: a kept record holds it as what it is of
// that one, when that one is kept apart, rather than keep it apart too.
struct Beside {
    bool operator==(const Beside&) const = default;
};
inline constexpr Beside beside{};

}  // namespace jolt::keep
