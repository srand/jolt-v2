#include "builtin/builtin.hpp"

namespace jolt::builtin {

namespace {

constexpr char cxxRules[] = {
#embed "cxx.rules"
    , '\0'};

}  // namespace

const std::vector<std::pair<std::string, std::string>>& RuleFiles() {
    static const std::vector<std::pair<std::string, std::string>> files = {
        {"<builtin>/cxx.rules", std::string(cxxRules)},
    };
    return files;
}

}  // namespace jolt::builtin
