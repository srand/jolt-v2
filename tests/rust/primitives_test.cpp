// Unit tests of the primitives of rule.rust.executable and rule.rust.test
// (RUST-001, RUST-002): their commands, inputs, listings and the jobs a
// listing creates.
#include "rust/primitives.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>

using namespace jolt::rust;
using jolt::dsl::Value;

namespace {

const std::map<std::string, std::string> single = {
    {"tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\n"},
    {"tool/Cargo.lock", "version = 4\n"},
    {"tool/src/main.rs", "fn main() {}\n"},
    {"tool/jolt.build", ""},
};

const std::map<std::string, std::string> workspace = {
    {"tool/Cargo.toml", "[workspace]\nmembers = [\"parse\", \"store\"]\n"},
    {"tool/Cargo.lock", "version = 4\n"},
    {"tool/parse/Cargo.toml", "[package]\nname = \"parse\"\n"},
    {"tool/parse/src/lib.rs", ""},
    {"tool/store/Cargo.toml", "[package]\nname = \"store\"\n[dependencies]\nparse = { path = \"../parse\" }\n"},
    {"tool/store/src/lib.rs", ""},
};

jolt::cxx::Context context(const std::map<std::string, std::string>& tree = single) {
    jolt::cxx::Context c;
    c.toolchain = "gcc";
    c.target_os = "linux";
    c.target_arch = "amd64";
    c.task_name = "tool";
    c.config_name = "linux-amd64";
    c.read_file = [tree](const std::string& p) -> std::optional<std::string> {
        auto it = tree.find(p);
        if (it == tree.end()) return std::nullopt;
        return it->second;
    };
    c.files_below = [tree](const std::string& dir) {
        std::vector<std::string> out;
        for (const auto& [p, _] : tree) {
            if (dir == "." || p.starts_with(dir + "/")) out.push_back(p);
        }
        return out;
    };
    return c;
}

jolt::cxx::FieldValues fields() {
    jolt::cxx::FieldValues f;
    f["workspace"] = Value::Path("tool");
    f["crates"] = Value::Generated("tool@linux-amd64/rust.executable#0", "crates/");
    f["package"] = Value::String("");
    f["bin"] = Value::String("");
    f["profile"] = Value::String("release");
    return f;
}

std::string plain(const Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

std::string args(const jolt::cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) s += plain(a) + " ";
    return s;
}

jolt::cxx::Command command(const std::string& kind, const jolt::cxx::FieldValues& f, const jolt::cxx::Context& ctx) {
    auto c = jolt::rust::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&c)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<jolt::cxx::Command>(c);
}

}  // namespace

TEST(RUST001, S01_TheBuildJobRunsCargoBuildForTheDefaultTargetAndTheSingleBinary) {
    auto cmd = command("rust.build", fields(), context());
    std::string a = args(cmd);
    EXPECT_NE(a.find("-- build --offline --locked --release --target x86_64-unknown-linux-gnu --bin tool "), std::string::npos) << a;
    EXPECT_NE(a.find("${rust.helper} build --cargo=${rust.cargo} --rustc=${rust.rustc} --workspace=tool "), std::string::npos) << a;
    EXPECT_NE(a.find("--linker=${toolchain.cc}"), std::string::npos) << a;
    EXPECT_EQ(a.find("--cc="), std::string::npos) << a;
    EXPECT_NE(a.find("--out=${out}/tool "), std::string::npos) << a;
    EXPECT_EQ(cmd.outputs, std::vector<std::string>{"tool"});
    std::vector<std::string> inputs;
    for (const auto& v : cmd.inputs) inputs.push_back(v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"tool/Cargo.lock", "tool/Cargo.toml", "tool/jolt.build", "tool/src/main.rs", "crates/"}));
    EXPECT_TRUE(cmd.candidates.empty());
}

TEST(RUST001, TheParamsGiveCargosArguments) {
    auto f = fields();
    f["package"] = Value::String("tool");
    f["bin"] = Value::String("tool");
    f["profile"] = Value::String("dist");
    f["features"] = Value::List({Value::String("a"), Value::String("b")});
    std::string a = args(command("rust.build", f, context()));
    EXPECT_NE(a.find("--profile dist --target x86_64-unknown-linux-gnu -p tool --bin tool --features a,b"), std::string::npos) << a;
}

TEST(RUST001, TheTargetFollowsTheConfigurationUnlessTheToolchainSetsIt) {
    EXPECT_EQ(DefaultTarget("linux", "arm64"), "aarch64-unknown-linux-gnu");
    EXPECT_EQ(DefaultTarget("macos", "amd64"), "x86_64-apple-darwin");
    EXPECT_EQ(DefaultTarget("macos", "arm64"), "aarch64-apple-darwin");
    EXPECT_EQ(DefaultTarget("windows", "amd64"), "x86_64-pc-windows-msvc");
    EXPECT_EQ(DefaultTarget("windows", "arm64"), "aarch64-pc-windows-msvc");
    EXPECT_FALSE(DefaultTarget("none", "armv7m"));
    // S03: a toolchain definition's target.
    auto ctx = context();
    ctx.rust_target = "x86_64-unknown-linux-musl";
    std::string a = args(command("rust.build", fields(), ctx));
    EXPECT_NE(a.find("--target x86_64-unknown-linux-musl"), std::string::npos) << a;
    auto win = context();
    win.target_os = "windows";
    EXPECT_EQ(command("rust.build", fields(), win).outputs, std::vector<std::string>{"tool.exe"});
}

TEST(RUST001, S04_WithCcTheJobGetsTheCToolchainAndTheDependenciesLibraries) {
    auto f = fields();
    f["cc"] = Value::Bool(true);
    f["incpaths"] = Value::List({Value::Generated("crc@linux-amd64/cxx.library#0", "include")});
    f["defines"] = Value::List({Value::String("CRC_FAST")});
    f["archives"] = Value::List({Value::Generated("crc@linux-amd64/cxx.library#1", "libcrc.a")});
    f["libs"] = Value::List({Value::String("m")});
    auto cmd = command("rust.build", f, context());
    std::string a = args(cmd);
    for (const char* s : {"--cc=${toolchain.cc}", "--cxx=${toolchain.cxx}", "--ar=${toolchain.ar}", "--cflag=-Iinclude", "--cflag=-DCRC_FAST",
                          "--archive=libcrc.a", "--lib=m"}) {
        EXPECT_NE(a.find(s), std::string::npos) << s << "\n" << a;
    }
    EXPECT_TRUE(std::any_of(cmd.inputs.begin(), cmd.inputs.end(), [](const Value& v) { return v.text == "libcrc.a"; }));
}

// generated (PROTO-003): a directory of generated sources, an input of the
// job, which the helper names by JOLT_GENERATED_DIR.
TEST(RUST001, AGeneratedDirectoryIsAnInputGivenToTheHelper) {
    auto f = fields();
    f["generated"] = Value::List({Value::Generated("tool@linux-amd64/protobuf.rust#0", "gen/")});
    auto cmd = command("rust.build", f, context());
    EXPECT_NE(args(cmd).find("--generated=gen/ "), std::string::npos) << args(cmd);
    EXPECT_TRUE(std::any_of(cmd.inputs.begin(), cmd.inputs.end(), [](const Value& v) { return v.text == "gen/" && !v.producer.empty(); }));
    f["generated"] = Value::List({Value::Generated("a/x#0", "a/"), Value::Generated("a/x#0", "b/")});
    auto c = jolt::rust::Translate("rust.build", f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(c));
    EXPECT_NE(std::get<std::string>(c).find("at most one"), std::string::npos);
}

// generated may also be a directory of the workspace: its files are the
// job's inputs, so that they count in its fingerprint by their contents,
// once each (PROTO-003 rule 3).
TEST(PROTO003, AGeneratedWorkspaceDirectoryCountsByItsFiles) {
    auto tree = single;
    tree["gen/api.rs"] = "pub struct Hello;\n";
    tree["gen/sub/more.rs"] = "";
    tree["tool/src/gen/inner.rs"] = "";
    auto f = fields();
    f["generated"] = Value::List({Value::Path("gen")});
    auto cmd = command("rust.build", f, context(tree));
    auto has = [&](const std::string& p) { return std::count_if(cmd.inputs.begin(), cmd.inputs.end(), [&](const Value& v) { return v.text == p; }); };
    EXPECT_EQ(has("gen/api.rs"), 1);
    EXPECT_EQ(has("gen/sub/more.rs"), 1);
    EXPECT_EQ(has("gen"), 0);
    EXPECT_NE(args(cmd).find("--generated=gen "), std::string::npos) << args(cmd);
    // A directory inside the package's is among its files already.
    f["generated"] = Value::List({Value::Path("tool/src/gen")});
    cmd = command("rust.build", f, context(tree));
    EXPECT_EQ(has("tool/src/gen/inner.rs"), 1);
}

// Every test job a listing creates reads the generated directory, whichever
// package includes its files (PROTO-003 rule 3, RUST-002).
TEST(PROTO003, EveryCreatedTestJobReadsTheGeneratedDirectory) {
    auto tree = workspace;
    tree["gen/api.rs"] = "";
    auto f = fields();
    f.erase("bin");
    f["profile"] = Value::String("test");
    for (const auto& generated : {Value::Path("gen"), Value::Generated("tool.test@linux-amd64/protobuf.rust#0", "rust/")}) {
        f["generated"] = Value::List({generated});
        auto cmd = command("rust.list", f, context(tree));
        jolt::dsl::DeclaredJob list;
        list.id = "tool.test@linux-amd64/rust.test#1";
        list.kind = "rust.list";
        list.fields = f;
        list.inputs = cmd.inputs;
        list.run = cmd.run;
        list.outputs = cmd.outputs;
        std::vector<ListedPackage> listed = {{"parse", "tool/parse", true, {}}, {"store", "tool/store", true, {"tool/parse"}}};
        auto created = jolt::rust::CreatedJobs(list, EncodeListing(listed));
        ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
        const std::string want = generated.producer.empty() ? "gen/api.rs" : "rust/";
        for (const auto& j : std::get<std::vector<jolt::cmake::native::CreatedJob>>(created)) {
            EXPECT_TRUE(std::any_of(j.job.inputs.begin(), j.job.inputs.end(), [&](const Value& v) { return v.text == want; })) << j.label << " " << want;
            std::string a;
            for (const auto& v : j.job.run) a += plain(v) + " ";
            EXPECT_NE(a.find("--generated="), std::string::npos) << a;
        }
    }
}

TEST(RUST001, ABinaryMustBeChosenAmongSeveral) {
    auto tree = single;
    tree["tool/src/bin/other.rs"] = "";
    auto c = jolt::rust::Translate("rust.build", fields(), context(tree));
    ASSERT_TRUE(std::holds_alternative<std::string>(c));
    EXPECT_NE(std::get<std::string>(c).find("has the binaries \"other\", \"tool\"; set bin"), std::string::npos) << std::get<std::string>(c);
    auto noLock = single;
    noLock.erase("tool/Cargo.lock");
    c = jolt::rust::Translate("rust.build", fields(), context(noLock));
    ASSERT_TRUE(std::holds_alternative<std::string>(c));
    EXPECT_NE(std::get<std::string>(c).find("has no Cargo.lock"), std::string::npos);
}

TEST(RUST002, S01_TheTestJobTestsTheWorkspaceWithTheFilterAfterDashes) {
    auto f = fields();
    f.erase("bin");
    f["profile"] = Value::String("test");
    f["filter"] = Value::String("escape");
    auto cmd = command("rust.test", f, context(workspace));
    std::string a = args(cmd);
    EXPECT_NE(a.find("-- test --offline --locked --profile test --target x86_64-unknown-linux-gnu --workspace --no-fail-fast -- escape "),
              std::string::npos)
        << a;
    EXPECT_NE(a.find("--report=${out}/rust.test/all.report"), std::string::npos) << a;
    EXPECT_EQ(cmd.outputs, std::vector<std::string>{"rust.test/all.report"});
}

TEST(RUST002, S02_TheListingCreatesOneTestJobPerPackageWithItsDependenciesFilesAsInputs) {
    auto f = fields();
    f.erase("bin");
    f["profile"] = Value::String("test");
    auto cmd = command("rust.list", f, context(workspace));
    jolt::dsl::DeclaredJob list;
    list.id = "tool.test@linux-amd64/rust.test#1";
    list.kind = "rust.list";
    list.fields = f;
    list.inputs = cmd.inputs;
    list.run = cmd.run;
    list.outputs = cmd.outputs;
    std::vector<ListedPackage> listed = {{"parse", "tool/parse", true, {}}, {"store", "tool/store", true, {"tool/parse"}}};
    std::string listing = EncodeListing(listed);
    auto decoded = DecodeListing(listing);
    ASSERT_TRUE(std::holds_alternative<std::vector<ListedPackage>>(decoded));
    EXPECT_EQ(std::get<std::vector<ListedPackage>>(decoded)[1].deps, std::vector<std::string>{"tool/parse"});
    auto created = jolt::rust::CreatedJobs(list, listing);
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(created);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].label, "parse");
    EXPECT_EQ(jobs[0].job.kind, "rust.test");
    EXPECT_EQ(jobs[0].job.fields.at("package").Plain(), "parse");
    std::string a;
    for (const auto& v : jobs[0].job.run) a += plain(v) + " ";
    EXPECT_NE(a.find("${rust.helper} test "), std::string::npos) << a;
    EXPECT_NE(a.find("--report=${out}/rust.test/parse.report --depfile=${out}/rust.d"), std::string::npos) << a;
    EXPECT_NE(a.find("--target x86_64-unknown-linux-gnu -p parse --no-fail-fast"), std::string::npos) << a;
    EXPECT_EQ(a.find("--listing"), std::string::npos) << a;
    auto texts = [](const std::vector<Value>& v) {
        std::vector<std::string> out;
        for (const auto& x : v) out.push_back(x.text);
        return out;
    };
    // S04: parse reads its own files; store's are candidates, by path only.
    EXPECT_EQ(texts(jobs[0].job.inputs),
              (std::vector<std::string>{"tool/Cargo.lock", "tool/Cargo.toml", "tool/parse/Cargo.toml", "tool/parse/src/lib.rs", "tool/store/Cargo.toml", "crates/"}));
    EXPECT_EQ(texts(jobs[0].job.candidates), std::vector<std::string>{"tool/store/src/lib.rs"});
    EXPECT_EQ(jobs[0].job.depfile, "rust.d");
    // store reads parse's files too, which it depends on.
    EXPECT_EQ(texts(jobs[1].job.inputs), (std::vector<std::string>{"tool/Cargo.lock", "tool/Cargo.toml", "tool/parse/Cargo.toml", "tool/parse/src/lib.rs",
                                                                    "tool/store/Cargo.toml", "tool/store/src/lib.rs", "crates/"}));
    EXPECT_TRUE(jobs[1].job.candidates.empty());
    EXPECT_EQ(jobs[1].job.outputs, std::vector<std::string>{"rust.test/store.report"});
}

TEST(RUST002, APackageWithoutTestsGetsNoJob) {
    jolt::dsl::DeclaredJob list;
    list.id = "x/rust.test#1";
    list.kind = "rust.list";
    auto created = jolt::rust::CreatedJobs(list, EncodeListing({{"parse", "", false, {}}}));
    EXPECT_TRUE(std::get<std::vector<jolt::cmake::native::CreatedJob>>(created).empty());
    EXPECT_TRUE(std::holds_alternative<std::string>(jolt::rust::CreatedJobs(list, "bogus\n")));
}

TEST(RUST002, S03_AFailedTestJobNamesItsFailedTests) {
    jolt::dsl::DeclaredJob j;
    j.kind = "rust.test";
    std::string report = R"(<?xml version="1.0" encoding="UTF-8"?>
<testsuites tests="1" failures="1" disabled="0" errors="0" time="0" name="AllTests">
  <testsuite name="parse" tests="1" failures="1" disabled="0" skipped="0" errors="0" time="0">
    <testcase name="parse::tests::escape" classname="parse" time="0">
      <failure message="Failed" type="">bad</failure>
    </testcase>
  </testsuite>
</testsuites>
)";
    EXPECT_EQ(jolt::rust::Failure(j, 101, report), "cargo test failed: parse: parse::tests::escape");
    j.kind = "rust.build";
    EXPECT_EQ(jolt::rust::Failure(j, 101, std::nullopt), "cargo build exited with code 101");
}

// S07: without cc, no C/C++ library is linked in and the job gets no CC,
// CXX or AR, even when its dependencies publish archives; the
// configuration's C/C++ toolchain still links the program, as cargo's
// linker (rule 5).
TEST(RUST001, S07_WithoutCcTheCToolchainStillLinksTheProgram) {
    auto f = fields();
    f["incpaths"] = Value::List({Value::Generated("crc@linux-amd64/cxx.library#0", "include")});
    f["archives"] = Value::List({Value::Generated("crc@linux-amd64/cxx.library#1", "libcrc.a")});
    f["libs"] = Value::List({Value::String("m")});
    auto cmd = command("rust.build", f, context());
    std::string a = args(cmd);
    EXPECT_NE(a.find("--linker=${toolchain.cc}"), std::string::npos) << a;
    for (const char* s : {"--cc=", "--cxx=", "--ar=", "--cflag=", "--archive=", "--lib="}) EXPECT_EQ(a.find(s), std::string::npos) << s << "\n" << a;
    EXPECT_FALSE(std::any_of(cmd.inputs.begin(), cmd.inputs.end(), [](const Value& v) { return v.text == "libcrc.a"; }));
    // A configuration without a C/C++ toolchain: cargo's own linker.
    auto ctx = context();
    ctx.toolchain.clear();
    EXPECT_EQ(args(command("rust.build", f, ctx)).find("--linker="), std::string::npos);
}
