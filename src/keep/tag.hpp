// The annotation for a member that a kept record leaves out (ADR-0025):
// state of one build, or something a later build makes again. A member of
// a type that can't be written (a function, a plain pointer) must carry it.
#pragma once

namespace jolt::keep {

struct Skip {
    bool operator==(const Skip&) const = default;
};
inline constexpr Skip skip{};

}  // namespace jolt::keep
