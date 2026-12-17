// Unit tests of the primitive go.modules (GO-003): go.mod and go.sum, the
// h1: hashes, the module cache's layout and the proxy.
#include "golang/modules.hpp"
#include "files/paths.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>


using namespace jolt::golang;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

// A module zip of example.com/greet v1.0.0, whose h1: hashes go computed
// (go mod download -json, go 1.26): they depend only on the names and
// contents of its files.
const std::string greetMod = "module example.com/greet\n\ngo 1.21\n";
const std::string greetGo = "package greet\n\nfunc Hello() string { return \"hello\" }\n";
const char* greetZipHash = "h1:Cyzl74wJDK4aATZ9tluRCV2ZXyC/qhACOz5SB42oGQc=";
const char* greetModHash = "h1:rcTgdhGf2dvXrNywJG0jkV+0342RC7PiKN0YX33Ej6Y=";

void writeZip(const std::string& file, const std::vector<std::pair<std::string, std::string>>& files) {
    auto [f, err] = gopp::os::Create(file);
    ASSERT_FALSE(err);
    auto w = gopp::make_ptr<gopp::zip::Writer>(f);
    for (const auto& [name, text] : files) {
        auto [fw, cerr] = w->Create(name);
        ASSERT_FALSE(cerr);
        ASSERT_FALSE(gopp::io::WriteString(*fw, text).second);
    }
    ASSERT_FALSE(w->Close());
    f->Close();
}

std::string readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    return std::string(gopp::asStringView(data));
}

std::string tempDir(const std::string& name) {
    auto [home, set] = gos::LookupEnv("HOME");
    std::string d = filepath::Join(set ? home.str() : std::string("."), ".cache", "jolt-tests", "gomod-" + std::to_string(gos::Getpid()) + "-" + name).str();
    (void)gos::RemoveAll(d);
    (void)gos::MkdirAll(d, 0777);
    return d;
}

GoMod mod(std::string_view text) {
    auto m = ParseGoMod(text);
    EXPECT_TRUE(std::holds_alternative<GoMod>(m));
    return std::holds_alternative<GoMod>(m) ? std::get<GoMod>(m) : GoMod{};
}

std::vector<SumLine> sum(std::string_view text) {
    auto s = ParseGoSum(text);
    EXPECT_TRUE((std::holds_alternative<std::vector<SumLine>>(s)));
    return std::holds_alternative<std::vector<SumLine>>(s) ? std::get<std::vector<SumLine>>(s) : std::vector<SumLine>{};
}

}  // namespace

TEST(GO003, HashesAreGosH1Hashes) {
    EXPECT_EQ(HashMod(greetMod), greetModHash);
    auto h = Hash1({{"example.com/greet@v1.0.0/greet.go", greetGo}, {"example.com/greet@v1.0.0/go.mod", greetMod}});
    ASSERT_EQ(h.index(), 0u);
    EXPECT_EQ(std::get<0>(h), greetZipHash);
    // The names are sorted: their order doesn't matter.
    EXPECT_EQ(std::get<0>(Hash1({{"example.com/greet@v1.0.0/go.mod", greetMod}, {"example.com/greet@v1.0.0/greet.go", greetGo}})), greetZipHash);
    EXPECT_EQ(Hash1({{"a\nb", ""}}).index(), 1u);
}

TEST(GO003, HashZipHashesTheFilesOfTheZip) {
    std::string d = tempDir("hashzip");
    writeZip(filepath::Join(d, "m.zip").str(), {{"example.com/greet@v1.0.0/go.mod", greetMod}, {"example.com/greet@v1.0.0/greet.go", greetGo}});
    auto h = HashZip(filepath::Join(d, "m.zip").str());
    ASSERT_EQ(h.index(), 0u) << std::get<1>(h);
    EXPECT_EQ(std::get<0>(h), greetZipHash);
    (void)gos::WriteFile(filepath::Join(d, "bad.zip"), "not a zip", 0666);
    EXPECT_EQ(HashZip(filepath::Join(d, "bad.zip").str()).index(), 1u);
    (void)gos::RemoveAll(d);
}

TEST(GO003, PathsAndVersionsAreEscapedForTheProxyAndTheModuleCache) {
    EXPECT_EQ(Escape("github.com/BurntSushi/toml"), "github.com/!burnt!sushi/toml");
    EXPECT_EQ(Escape("v1.6.0"), "v1.6.0");
    EXPECT_EQ(Escape("v0.0.0-20240101-ABC"), "v0.0.0-20240101-!a!b!c");
}

TEST(GO003, ParseGoSumReadsZipAndGoModLines) {
    auto s = sum("github.com/google/uuid v1.6.0 h1:AAA=\ngithub.com/google/uuid v1.6.0/go.mod h1:BBB=\n\n");
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].path, "github.com/google/uuid");
    EXPECT_EQ(s[0].version, "v1.6.0");
    EXPECT_FALSE(s[0].mod);
    EXPECT_EQ(s[0].hash, "h1:AAA=");
    EXPECT_TRUE(s[1].mod);
    EXPECT_EQ(s[1].version, "v1.6.0");
    EXPECT_EQ(s[1].line, 2);
    auto bad = ParseGoSum("a v1 h1:x\nb v1\n");
    ASSERT_TRUE(std::holds_alternative<ParseError>(bad));
    EXPECT_EQ(std::get<ParseError>(bad).line, 2);
}

TEST(GO003, ParseGoModReadsModuleRequireAndReplaceAloneAndInBlocks) {
    auto m = mod(R"(// a comment
module "example.com/svc"

go 1.23

require github.com/google/uuid v1.6.0
require (
	golang.org/x/sync v0.10.0 // indirect
	golang.org/x/text v0.21.0
)
replace golang.org/x/text => golang.org/x/text v0.20.0
replace (
	example.com/lib v1.0.0 => ./lib
)
exclude golang.org/x/net v0.1.0
)");
    EXPECT_EQ(m.module, "example.com/svc");
    ASSERT_EQ(m.requires_.size(), 3u);
    EXPECT_EQ(m.requires_[1].path, "golang.org/x/sync");
    EXPECT_EQ(m.requires_[1].version, "v0.10.0");
    EXPECT_EQ(m.requires_[1].line, 8);
    ASSERT_EQ(m.replaces.size(), 2u);
    EXPECT_EQ(m.replaces[0].new_path, "golang.org/x/text");
    EXPECT_EQ(m.replaces[0].new_version, "v0.20.0");
    EXPECT_EQ(m.replaces[1].version, "v1.0.0");
    EXPECT_EQ(m.replaces[1].new_path, "./lib");
    EXPECT_TRUE(m.replaces[1].new_version.empty());
    EXPECT_TRUE(std::holds_alternative<ParseError>(ParseGoMod("require (\nx v1\n")));
    EXPECT_TRUE(std::holds_alternative<ParseError>(ParseGoMod("require x\n")));
}

TEST(GO003, EveryLineOfGoSumIsFetched) {
    auto m = mod("module example.com/svc\nrequire github.com/google/uuid v1.6.0\n");
    auto s = sum("github.com/google/uuid v1.6.0 h1:AAA=\ngithub.com/google/uuid v1.6.0/go.mod h1:BBB=\nexample.com/other v0.1.0/go.mod h1:CCC=\n");
    auto p = Plan(m, s, "svc/go.mod", "svc/go.sum");
    ASSERT_EQ(p.index(), 0u) << std::get<1>(p);
    const auto& f = std::get<0>(p);
    ASSERT_EQ(f.size(), 3u);
    EXPECT_TRUE(f[0].zip);
    EXPECT_EQ(f[0].hash, "h1:AAA=");
    EXPECT_FALSE(f[1].zip);
    EXPECT_EQ(f[2].path, "example.com/other");
    EXPECT_FALSE(f[2].zip);
}

TEST(GO003, S04_ARequiredModuleMissingFromGoSumIsAnError) {
    auto m = mod("module example.com/svc\nrequire (\n\tgithub.com/google/uuid v1.6.0\n\tgolang.org/x/sync v0.10.0\n)\n");
    auto s = sum("github.com/google/uuid v1.6.0 h1:AAA=\ngithub.com/google/uuid v1.6.0/go.mod h1:BBB=\n");
    auto p = Plan(m, s, "svc/go.mod", "svc/go.sum");
    ASSERT_EQ(p.index(), 1u);
    const std::string& e = std::get<1>(p);
    EXPECT_NE(e.find("golang.org/x/sync v0.10.0"), std::string::npos) << e;
    EXPECT_NE(e.find("svc/go.sum"), std::string::npos) << e;
    EXPECT_NE(e.find("svc/go.mod:4"), std::string::npos) << e;
}

TEST(GO003, ReplacementsDecideWhatGoSumMustList) {
    auto s = sum("golang.org/x/text v0.20.0/go.mod h1:A=\n");
    // A module replaced by another version needs that version's go.mod.
    auto m = mod("module m\nrequire golang.org/x/text v0.21.0\nreplace golang.org/x/text => golang.org/x/text v0.20.0\n");
    EXPECT_EQ(Plan(m, s, "go.mod", "go.sum").index(), 0u);
    // A module replaced by a directory inside the module needs nothing.
    auto local = mod("module m\nrequire example.com/lib v1.0.0\nreplace example.com/lib => ./lib\n");
    EXPECT_EQ(Plan(local, s, "go.mod", "go.sum").index(), 0u);
}

TEST(GO003, AReplacementDirectoryOutsideTheModuleIsAnError) {
    for (const char* dir : {"../lib", "/abs/lib", "./a/../../lib"}) {
        auto m = mod(std::string("module m\nreplace example.com/lib => ") + dir + "\n");
        auto p = Plan(m, {}, "svc/go.mod", "svc/go.sum");
        ASSERT_EQ(p.index(), 1u) << dir;
        const std::string& e = std::get<1>(p);
        EXPECT_NE(e.find("svc/go.mod:2"), std::string::npos) << e;
        EXPECT_NE(e.find(std::string("replace example.com/lib => ") + dir), std::string::npos) << e;
    }
}

TEST(GO003, TheProxyIsGoproxysFirstHttpsEntryOrTheDefault) {
    auto url = [](const std::string& v) {
        auto p = ProxyURL(v);
        return p.index() == 0 ? std::get<0>(p) : "error: " + std::get<1>(p);
    };
    EXPECT_EQ(url(""), "https://proxy.golang.org");
    EXPECT_EQ(url("https://goproxy.example/"), "https://goproxy.example");
    EXPECT_EQ(url("https://a.example,direct"), "https://a.example");
    EXPECT_EQ(url("https://a.example|https://b.example"), "https://a.example");
}

TEST(GO003, S06_TheFirstHttpsEntryOfAGoproxyListIsTheProxy) {
    auto p = ProxyURL("http://plain.example,https://goproxy.example|direct");
    ASSERT_EQ(p.index(), 0u);
    EXPECT_EQ(std::get<0>(p), "https://goproxy.example");
}

TEST(GO003, S07_AGoproxyWithoutAnHttpsEntryIsAnError) {
    for (const char* v : {"direct", "off", "http://proxy.example", "file:///srv/proxy,direct"}) {
        auto p = ProxyURL(v);
        ASSERT_EQ(p.index(), 1u) << v;
        EXPECT_NE(std::get<1>(p).find("GOPROXY"), std::string::npos) << std::get<1>(p);
        EXPECT_NE(std::get<1>(p).find(std::string("\"") + v + "\""), std::string::npos) << std::get<1>(p);
    }
}

TEST(GO003, TheFingerprintCoversTheJobsProxyUrl) {
    ModulesJob a{"svc", "https://a.example"}, b{"svc", "https://b.example,direct"}, c{"svc", "https://a.example/"};
    EXPECT_EQ(ModulesInfluences(a), (std::vector<std::vector<std::string>>{{"proxy", "https://a.example"}}));
    EXPECT_NE(ModulesInfluences(a), ModulesInfluences(b));
    EXPECT_EQ(ModulesInfluences(a), ModulesInfluences(c));
}

TEST(GO003, TheJobReadsGoModAndGoSumOfItsModule) {
    jolt::cxx::FieldValues f;
    f["module"] = jolt::dsl::Value::Path("svc");
    auto j = CheckModules(f, "svc");
    ASSERT_EQ(j.index(), 0u);
    EXPECT_EQ(ModulesInputs(std::get<ModulesJob>(j)), (std::vector<std::string>{"svc/go.mod", "svc/go.sum"}));
    f["module"] = jolt::dsl::Value::Path(".");
    EXPECT_EQ(ModulesInputs(std::get<ModulesJob>(CheckModules(f, "svc"))), (std::vector<std::string>{"go.mod", "go.sum"}));
    EXPECT_EQ(ModulesOutputs(), (std::vector<std::string>{"modcache/"}));
    f["module"] = jolt::dsl::Value::Generated("job1", "src");
    EXPECT_EQ(CheckModules(f, "svc").index(), 1u);
}

TEST(GO003, UnpackZipKeepsEntriesBelowTheModulesDirectory) {
    std::string d = tempDir("unpack");
    writeZip(filepath::Join(d, "m.zip").str(), {{"example.com/greet@v1.0.0/go.mod", greetMod}, {"example.com/greet@v1.0.0/sub/a.go", "package sub\n"}});
    ASSERT_EQ(UnpackZip(filepath::Join(d, "m.zip").str(), "example.com/greet", "v1.0.0", filepath::Join(d, "out").str()), std::nullopt);
    EXPECT_EQ(readFile(filepath::Join(d, "out/go.mod").str()), greetMod);
    EXPECT_EQ(readFile(filepath::Join(d, "out/sub/a.go").str()), "package sub\n");
    writeZip(filepath::Join(d, "other.zip").str(), {{"example.com/other@v1.0.0/go.mod", greetMod}});
    auto e = UnpackZip(filepath::Join(d, "other.zip").str(), "example.com/greet", "v1.0.0", filepath::Join(d, "out2").str());
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("example.com/other@v1.0.0/go.mod"), std::string::npos) << *e;
    writeZip(filepath::Join(d, "escape.zip").str(), {{"example.com/greet@v1.0.0/../../x", "x"}});
    EXPECT_TRUE(UnpackZip(filepath::Join(d, "escape.zip").str(), "example.com/greet", "v1.0.0", filepath::Join(d, "out3").str()));
    (void)gos::RemoveAll(d);
}
