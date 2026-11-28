#include "builtin/builtin.hpp"

namespace jolt::builtin {

namespace {

constexpr char cxxRules[] = {
#embed "cxx.rules"
    , '\0'};

constexpr char cmakeRules[] = {
#embed "cmake.rules"
    , '\0'};

constexpr char httpRules[] = {
#embed "http.rules"
    , '\0'};

constexpr char googletestRules[] = {
#embed "googletest.rules"
    , '\0'};

}  // namespace

const std::vector<std::pair<std::string, std::string>>& RuleFiles() {
    static const std::vector<std::pair<std::string, std::string>> files = {
        {"<builtin>/cxx.rules", std::string(cxxRules)},
        {"<builtin>/cmake.rules", std::string(cmakeRules)},
        {"<builtin>/http.rules", std::string(httpRules)},
        {"<builtin>/googletest.rules", std::string(googletestRules)},
    };
    return files;
}

}  // namespace jolt::builtin
