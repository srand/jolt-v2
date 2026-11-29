#include "builtin/builtin.hpp"

namespace jolt::builtin {

namespace {

constexpr char cxxRules[] = {
#embed "cxx.rules"
    , '\0'};

constexpr char cmakeRules[] = {
#embed "cmake.rules"
    , '\0'};

constexpr char mesonRules[] = {
#embed "meson.rules"
    , '\0'};

constexpr char httpRules[] = {
#embed "http.rules"
    , '\0'};

constexpr char googletestRules[] = {
#embed "googletest.rules"
    , '\0'};

constexpr char dockerRules[] = {
#embed "docker.rules"
    , '\0'};

}  // namespace

const std::vector<std::pair<std::string, std::string>>& RuleFiles() {
    static const std::vector<std::pair<std::string, std::string>> files = {
        {"<builtin>/cxx.rules", std::string(cxxRules)},
        {"<builtin>/cmake.rules", std::string(cmakeRules)},
        {"<builtin>/meson.rules", std::string(mesonRules)},
        {"<builtin>/http.rules", std::string(httpRules)},
        {"<builtin>/googletest.rules", std::string(googletestRules)},
        {"<builtin>/docker.rules", std::string(dockerRules)},
    };
    return files;
}

bool RunsThroughInterpreter(const std::string& name, const std::string& file) { return name == "meson" && file == "<builtin>/meson.rules"; }

}  // namespace jolt::builtin
