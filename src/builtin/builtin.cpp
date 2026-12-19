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

constexpr char ninjaRules[] = {
#embed "ninja.rules"
    , '\0'};

constexpr char autotoolsRules[] = {
#embed "autotools.rules"
    , '\0'};

constexpr char httpRules[] = {
#embed "http.rules"
    , '\0'};

constexpr char githubRules[] = {
#embed "github.rules"
    , '\0'};

constexpr char patchRules[] = {
#embed "patch.rules"
    , '\0'};

constexpr char filesRules[] = {
#embed "files.rules"
    , '\0'};

constexpr char gitRules[] = {
#embed "git.rules"
    , '\0'};

constexpr char googletestRules[] = {
#embed "googletest.rules"
    , '\0'};

constexpr char goRules[] = {
#embed "go.rules"
    , '\0'};

constexpr char rustRules[] = {
#embed "rust.rules"
    , '\0'};

constexpr char ociRules[] = {
#embed "oci.rules"
    , '\0'};

constexpr char protobufRules[] = {
#embed "protobuf.rules"
    , '\0'};

constexpr char flatbuffersRules[] = {
#embed "flatbuffers.rules"
    , '\0'};

constexpr char pythonRules[] = {
#embed "python.rules"
    , '\0'};

constexpr char coverageRules[] = {
#embed "coverage.rules"
    , '\0'};

constexpr char zigRules[] = {
#embed "zig.rules"
    , '\0'};

constexpr char dotnetRules[] = {
#embed "dotnet.rules"
    , '\0'};

constexpr char javaRules[] = {
#embed "java.rules"
    , '\0'};

constexpr char npmRules[] = {
#embed "npm.rules"
    , '\0'};

constexpr char sbomRules[] = {
#embed "sbom.rules"
    , '\0'};

constexpr char docsRules[] = {
#embed "docs.rules"
    , '\0'};

constexpr char k8sRules[] = {
#embed "k8s.rules"
    , '\0'};

constexpr char lintRules[] = {
#embed "lint.rules"
    , '\0'};

constexpr char presetsRules[] = {
#embed "presets.rules"
    , '\0'};

}  // namespace

const std::vector<std::pair<std::string, std::string>>& RuleFiles() {
    static const std::vector<std::pair<std::string, std::string>> files = {
        {"<builtin>/cxx.rules", std::string(cxxRules)},
        {"<builtin>/cmake.rules", std::string(cmakeRules)},
        {"<builtin>/meson.rules", std::string(mesonRules)},
        {"<builtin>/ninja.rules", std::string(ninjaRules)},
        {"<builtin>/autotools.rules", std::string(autotoolsRules)},
        {"<builtin>/http.rules", std::string(httpRules)},
        {"<builtin>/github.rules", std::string(githubRules)},
        {"<builtin>/patch.rules", std::string(patchRules)},
        {"<builtin>/files.rules", std::string(filesRules)},
        {"<builtin>/git.rules", std::string(gitRules)},
        {"<builtin>/googletest.rules", std::string(googletestRules)},
        {"<builtin>/oci.rules", std::string(ociRules)},
        {"<builtin>/go.rules", std::string(goRules)},
        {"<builtin>/rust.rules", std::string(rustRules)},
        {"<builtin>/protobuf.rules", std::string(protobufRules)},
        {"<builtin>/flatbuffers.rules", std::string(flatbuffersRules)},
        {"<builtin>/python.rules", std::string(pythonRules)},
        {"<builtin>/zig.rules", std::string(zigRules)},
        {"<builtin>/dotnet.rules", std::string(dotnetRules)},
        {"<builtin>/java.rules", std::string(javaRules)},
        {"<builtin>/npm.rules", std::string(npmRules)},
        {"<builtin>/coverage.rules", std::string(coverageRules)},
        {"<builtin>/sbom.rules", std::string(sbomRules)},
        {"<builtin>/docs.rules", std::string(docsRules)},
        {"<builtin>/k8s.rules", std::string(k8sRules)},
        {"<builtin>/lint.rules", std::string(lintRules)},
        {"<builtin>/presets.rules", std::string(presetsRules)},
    };
    return files;
}

bool RunsThroughInterpreter(const std::string& name, const std::string& file) {
    if (name == "meson" && file == "<builtin>/meson.rules") return true;
    // autoreconf and the Perl scripts it runs (AUTOTOOLS-001).
    return file == "<builtin>/autotools.rules" && (name == "autoreconf" || name == "autoconf" || name == "autoheader" || name == "autom4te" ||
                                                   name == "aclocal" || name == "automake");
}

bool IsBuiltinFile(const std::string& file) { return file.starts_with("<builtin>/"); }

}  // namespace jolt::builtin
