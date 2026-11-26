#include "dsl/source.hpp"

#include <format>

namespace jolt::dsl {

FileKind KindOf(std::string_view path) {
    auto slash = path.find_last_of("/\\");
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    if (name == "jolt.workspace") return FileKind::workspace;
    if (name.ends_with(".rules")) return FileKind::rules;
    if (name.ends_with(".classes")) return FileKind::classes;
    return FileKind::build;
}

std::string SyntaxError::String() const { return std::format("{}:{}:{}: {}", path, pos.line, pos.col, message); }

}  // namespace jolt::dsl
