// A job's description on the wire (contracts/scheduler.proto
// JobDescription, ADR-0006): converting the engine's influences to the
// contract's messages, through the wire format and back keeps the
// fingerprint (IDENT-INV-001), and a worker names the influences that
// differ from the client's (CACHE-INV-004).
#include "dist/wire.hpp"
#include "dist/worker_job.hpp"

#include <gopp/proto.hpp>

#include <gtest/gtest.h>

#include <cstring>
#include <format>
#include <string>
#include <vector>

using namespace jolt;
using namespace jolt::dist;

namespace {

ident::Digest d(std::uint8_t b) {
    ident::Digest x{};
    x.fill(b);
    return x;
}

dsl::Value str(const std::string& s) { return dsl::Value::String(s); }

// Influences with every field set, as a compile with a tool and host
// programs, system programs and libraries would have them.
ident::JobInfluences rich() {
    ident::JobInfluences j;
    j.kind = "cxx.compile";
    j.task = "lib";
    dsl::Value mixed;
    mixed.kind = dsl::Value::Kind::string;
    mixed.segments = {dsl::Segment(dsl::Segment::Kind::text, "-I"), dsl::Segment(dsl::Segment::Kind::placeholder, "out"),
                      dsl::Segment(dsl::Segment::Kind::path, "gen/a.h", "lib/proto#0")};
    j.params = {{"defines", dsl::Value::List({str("A"), str("B=1")})},
                {"opt", dsl::Value::Bool(true)},
                {"jobs", dsl::Value::Int(-4)},
                {"mem", dsl::Value::Size(1LL << 33)},
                {"timeout", dsl::Value::Duration(90)},
                {"src", dsl::Value::Path("lib/a.cpp")},
                {"gen", dsl::Value::Generated("lib/proto#0", "gen/a.pb.cc")},
                {"map", dsl::Value::Map({{"z", str("1")}, {"a", mixed}})},
                {"ph", dsl::Value::Placeholder("out")},
                {"empty", str("")}};
    j.config_reads = {{"cxx.std", str("c++26")}, {"os", str("linux")}};
    j.target_os = "linux";
    j.target_arch = "amd64";
    j.toolchain = d(0x11);
    ident::FileId a{"lib/a.cpp", d(0x22), false, std::nullopt};
    ident::FileId x{"lib/run.sh", d(0x23), true, std::nullopt};
    ident::FileId l{"lib/link.h", {}, false, std::string("a.h")};
    j.inputs = {a, x, l};
    j.generated = {{d(0x33), "gen/a.h"}};
    j.run = {{{ident::ArgPart::Kind::placeholder, "cxx", {}}},
             {{ident::ArgPart::Kind::text, "-c", {}}},
             {{ident::ArgPart::Kind::text, "-I", {}}, {ident::ArgPart::Kind::generated, "gen", d(0x33)}},
             {{ident::ArgPart::Kind::path, "lib/a.cpp", {}}}};
    j.outputs = {"a.o", "a.d"};
    j.env = {{"CC_LAUNCHER", "ccache"}};
    j.hosts = {{"python3", d(0x44)}, {"system:/bin/sh", d(0x45)}, {"syslib.openssl/ssl", d(0x46)}};
    ident::ToolInfluence t;
    t.name = "protoc";
    t.program = "bin/protoc";
    t.programs = {{"plugin", "bin/protoc-gen-gopp"}};
    t.generated = {{d(0x55), "bin/protoc"}};
    t.files = {{"tools/protoc.sh", d(0x56), true, std::nullopt}};
    j.tools = {t};
    j.candidate_headers = {"lib/a.h", "lib/b.h"};
    j.salt = "s1";
    j.taint = std::string("\x01\x02\x00\xff", 4);
    return j;
}

template <class M>
M throughTheWire(const M& m) {
    auto [wire, err] = gopp::proto::Marshal(m);
    EXPECT_TRUE(err == nullptr);
    M back;
    EXPECT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    return back;
}

ident::JobInfluences roundTrip(const ident::JobInfluences& j) {
    auto r = FromWire(throughTheWire(ToWire(j)));
    if (auto* err = std::get_if<std::string>(&r)) ADD_FAILURE() << *err;
    return std::get<ident::JobInfluences>(r);
}

}  // namespace

TEST(WireDIST001, InfluencesThroughTheWireKeepTheFingerprint) {
    auto j = rich();
    auto back = roundTrip(j);
    EXPECT_EQ(ident::Hex(ident::Fingerprint(back)), ident::Hex(ident::Fingerprint(j)));
    EXPECT_TRUE(ident::DiffInfluences(j, back).empty());
    // Field by field, too: what fingerprints treat as ordered stays so.
    ASSERT_EQ(back.params.size(), j.params.size());
    for (std::size_t k = 0; k < j.params.size(); ++k) {
        EXPECT_EQ(back.params[k].first, j.params[k].first);
        EXPECT_TRUE(back.params[k].second == j.params[k].second) << j.params[k].first;
    }
    EXPECT_EQ(back.outputs, j.outputs);
    EXPECT_EQ(back.taint, j.taint);
    EXPECT_EQ(back.inputs[2].link_target, std::optional<std::string>("a.h"));
    EXPECT_EQ(back.hosts.size(), 3u);
}

TEST(WireDIST001, SystemProgramsAndLibrariesAreListedApart) {
    auto p = ToWire(rich());
    ASSERT_EQ(p.Hosts.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(p.Hosts[0]->Name)), "python3");
    ASSERT_EQ(p.SystemPrograms.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(p.SystemPrograms[0]->Name)), "/bin/sh");
    ASSERT_EQ(p.Syslibs.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(p.Syslibs[0]->Name)), "openssl/ssl");
}

TEST(WireDIST001, MinimalInfluencesKeepTheFingerprint) {
    ident::JobInfluences j;
    j.kind = "job";
    j.task = "t";
    EXPECT_EQ(ident::Fingerprint(roundTrip(j)), ident::Fingerprint(j));
}

TEST(WireDIST001, ADigestThatIsntThirtyTwoBytesIsRefused) {
    auto p = ToWire(rich());
    p.Toolchain = p.Toolchain.Sub(0, 31);
    auto r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("toolchain"), std::string::npos) << std::get<std::string>(r);
}

TEST(WireDIST001, ADescriptionThroughTheWireKeepsItsExecution) {
    Description desc;
    desc.name = "lib cxx.compile a.o";
    desc.task_instance = "lib";
    desc.configuration = "linux-amd64-gcc";
    desc.os = "linux";
    desc.arch = "amd64";
    desc.fingerprint = d(0x99);
    desc.is_compile = true;
    desc.influences = rich();
    auto& e = desc.execution;
    e.input_tree = d(0x01);
    e.dependencies = {{d(0x02), d(0x03), "linux-amd64-gcc/net/headers", std::nullopt},
                      {d(0x04), d(0x05), "linux-amd64-gcc/net/archive", 7}};
    e.task_dir = "lib";
    e.steps = {{"configure", 3}, {"build", 2}};
    e.host_programs = {{"python3", {"../share/python3", "/opt/py*"}}, {"sh", {}, "/bin/sh"}};
    e.tools = {"protoc"};
    engine::ToolFiles tf;
    tf.program = dsl::Value::Generated("protoc#0", "bin/protoc");
    tf.programs = {{"plugin", dsl::Value::Path("tools/p")}};
    tf.files = {dsl::Value::Path("tools/p")};
    e.tool_files = {{"protoc", tf}};
    e.fields = {{"source", dsl::Value::Path("lib/a.cpp")}, {"std", str("c++26")}};
    e.language = "c++";
    e.resources.cpus = 4;
    e.resources.memory = 64LL << 30;
    e.resources.timeout = 600;
    engine::ExportedEnv env{"PATH", "+=", {str("${root}/bin")}, "tc", "deps/tc", {dsl::Value::Generated("tc#0", "bin/gcc")}};
    e.task_toolchain = engine::TaskToolchain{"gcc", "tc", str("cc"), str("c++"), str("ar"), str("/sysroot"), {env}};
    e.exported_env = {env};
    e.syslibs = {{"openssl", {"ssl", "crypto"}}};
    e.syslib_modules = {{"glib", "glib-2.0"}};
    e.staged_by_name = {{"lib/include/lib.h", "linux-amd64-gcc/lib/headers/lib/include/lib.h"}};
    desc.producers = {{"gen#0", d(0x0a)}, {"cfg#1", d(0x0b)}};

    auto r = FromWire(throughTheWire(ToWire(desc)));
    ASSERT_TRUE(std::holds_alternative<Description>(r)) << std::get<std::string>(r);
    const auto& back = std::get<Description>(r);
    EXPECT_EQ(back.name, desc.name);
    EXPECT_EQ(back.os + "/" + back.arch, "linux/amd64");
    EXPECT_EQ(back.fingerprint, desc.fingerprint);
    EXPECT_TRUE(back.is_compile);
    EXPECT_EQ(ident::Fingerprint(back.influences), ident::Fingerprint(desc.influences));
    const auto& b = back.execution;
    EXPECT_EQ(b.input_tree, e.input_tree);
    EXPECT_EQ(b.dependencies, e.dependencies);
    EXPECT_EQ(b.task_dir, "lib");
    EXPECT_EQ(b.steps, e.steps);
    EXPECT_EQ(b.host_programs, e.host_programs);
    EXPECT_EQ(b.tools, e.tools);
    ASSERT_EQ(b.tool_files.count("protoc"), 1u);
    EXPECT_TRUE(*b.tool_files.at("protoc").program == *tf.program);
    EXPECT_TRUE(b.tool_files.at("protoc").programs.at("plugin") == tf.programs.at("plugin"));
    EXPECT_EQ(b.fields.size(), 2u);
    EXPECT_TRUE(b.fields.at("std") == str("c++26"));
    EXPECT_EQ(b.language, "c++");
    EXPECT_EQ(b.resources.cpus, 4);
    EXPECT_EQ(b.resources.memory, std::optional<std::int64_t>(64LL << 30));
    EXPECT_EQ(b.resources.timeout, 600);
    ASSERT_TRUE(b.task_toolchain);
    EXPECT_EQ(b.task_toolchain->kind, "gcc");
    ASSERT_TRUE(b.task_toolchain->sysroot);
    EXPECT_TRUE(*b.task_toolchain->sysroot == str("/sysroot"));
    ASSERT_EQ(b.task_toolchain->env.size(), 1u);
    EXPECT_EQ(b.task_toolchain->env[0].root, "deps/tc");
    ASSERT_EQ(b.exported_env.size(), 1u);
    EXPECT_EQ(b.exported_env[0].op, "+=");
    EXPECT_TRUE(b.exported_env[0].root_files[0] == env.root_files[0]);
    EXPECT_EQ(b.syslibs, e.syslibs);
    EXPECT_EQ(b.syslib_modules, e.syslib_modules);
    EXPECT_EQ(b.staged_by_name, e.staged_by_name);
    EXPECT_EQ(back.producers, desc.producers);
}

// A job that starts an executable built with a toolchain from a task goes
// to a worker with that toolchain's C++ driver, sysroot and
// runtime_libpaths, by the executable's producer, and a task toolchain
// with its runtime_libpaths (DSL-034 rule 11, DSL-016 rule 12).
TEST(WireDSL034, TheRunToolchainsAndRuntimeLibpathsReachTheWorker) {
    Execution e;
    engine::TaskToolchain t;
    t.kind = "gcc";
    t.task = "gcc_sdk";
    t.cc = dsl::Value::Generated("sdk#0", "tree/bin/gcc");
    t.cxx = dsl::Value::Generated("sdk#0", "tree/bin/g++");
    t.ar = dsl::Value::Generated("sdk#0", "tree/bin/ar");
    t.runtime_libpaths = {dsl::Value::Generated("sdk#0", "tree/opt/hello/lib")};
    e.task_toolchain = t;
    engine::RunToolchain rt;
    rt.task = "gcc_sdk";
    rt.cxx = t.cxx;
    rt.sysroot = dsl::Value::Generated("sdk#0", "tree/sysroot");
    rt.runtime_libpaths = t.runtime_libpaths;
    e.run_toolchains["tests#3"] = rt;
    engine::RunToolchain bare;
    bare.task = "other_sdk";
    bare.cxx = dsl::Value::Generated("other#0", "bin/clang++");
    e.run_toolchains["gen#1"] = bare;
    auto p = ToWire(e);
    ASSERT_TRUE(p.TaskToolchain);
    EXPECT_EQ(p.TaskToolchain->RuntimeLibpaths.size(), 1u);
    ASSERT_EQ(p.RunToolchains.size(), 2u);
    auto r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<Execution>(r)) << std::get<std::string>(r);
    const Execution& back = std::get<Execution>(r);
    ASSERT_TRUE(back.task_toolchain);
    ASSERT_EQ(back.task_toolchain->runtime_libpaths.size(), 1u);
    EXPECT_TRUE(back.task_toolchain->runtime_libpaths[0] == t.runtime_libpaths[0]);
    ASSERT_EQ(back.run_toolchains.size(), 2u);
    const engine::RunToolchain& tests = back.run_toolchains.at("tests#3");
    EXPECT_EQ(tests.task, "gcc_sdk");
    EXPECT_TRUE(tests.cxx == rt.cxx);
    ASSERT_TRUE(tests.sysroot);
    EXPECT_TRUE(*tests.sysroot == *rt.sysroot);
    ASSERT_EQ(tests.runtime_libpaths.size(), 1u);
    EXPECT_TRUE(tests.runtime_libpaths[0] == rt.runtime_libpaths[0]);
    const engine::RunToolchain& gen = back.run_toolchains.at("gen#1");
    EXPECT_EQ(gen.task, "other_sdk");
    EXPECT_FALSE(gen.sysroot);
    EXPECT_TRUE(gen.runtime_libpaths.empty());
}

// A gcc or clang toolchain from a task goes to a worker with the objcopy,
// dsymutil and strip its export names, as paths in its artifact, which
// the worker resolves where it staged it (CXX-015, DSL-016 rule 12).
TEST(WireCXX015, ATaskToolchainsObjcopyDsymutilAndStripReachTheWorker) {
    Execution e;
    engine::TaskToolchain t;
    t.kind = "clang";
    t.task = "sdk";
    t.cc = dsl::Value::Generated("sdk#0", "tree/bin/clang");
    t.cxx = dsl::Value::Generated("sdk#0", "tree/bin/clang++");
    t.ar = dsl::Value::Generated("sdk#0", "tree/bin/llvm-ar");
    t.objcopy = dsl::Value::Generated("sdk#0", "tree/bin/llvm-objcopy");
    t.dsymutil = dsl::Value::Generated("tools#1", "bin/dsymutil");
    t.strip = dsl::Value::Generated("sdk#0", "tree/bin/strip");
    e.task_toolchain = t;
    auto p = ToWire(e);
    ASSERT_TRUE(p.TaskToolchain);
    ASSERT_TRUE(p.TaskToolchain->Objcopy);
    ASSERT_TRUE(p.TaskToolchain->Dsymutil);
    ASSERT_TRUE(p.TaskToolchain->Strip);
    EXPECT_EQ(std::string(p.TaskToolchain->Objcopy->Text), "tree/bin/llvm-objcopy");
    auto r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<Execution>(r)) << std::get<std::string>(r);
    const auto& back = std::get<Execution>(r).task_toolchain;
    ASSERT_TRUE(back);
    ASSERT_TRUE(back->objcopy);
    ASSERT_TRUE(back->dsymutil);
    ASSERT_TRUE(back->strip);
    EXPECT_TRUE(*back->objcopy == *t.objcopy);
    EXPECT_TRUE(*back->dsymutil == *t.dsymutil);
    EXPECT_TRUE(*back->strip == *t.strip);
    // A toolchain whose export names none of them has none.
    engine::TaskToolchain bare = t;
    bare.objcopy = bare.dsymutil = bare.strip = std::nullopt;
    e.task_toolchain = bare;
    p = ToWire(e);
    EXPECT_FALSE(p.TaskToolchain->Objcopy);
    EXPECT_FALSE(p.TaskToolchain->Dsymutil);
    EXPECT_FALSE(p.TaskToolchain->Strip);
    r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<Execution>(r)) << std::get<std::string>(r);
    const auto& none = std::get<Execution>(r).task_toolchain;
    ASSERT_TRUE(none);
    EXPECT_FALSE(none->objcopy);
    EXPECT_FALSE(none->dsymutil);
    EXPECT_FALSE(none->strip);
}

// An msvc toolchain from a task goes to a worker with its cl, link and
// lib, and the directories of the msvc CRT and the Windows SDK, in
// TaskToolchain's fields 8 to 12, not in cc, cxx and ar (DSL-016 rule 12).
TEST(WireDSL016, AnMsvcTaskToolchainKeepsItsLinkAndDirectories) {
    Execution e;
    engine::TaskToolchain t;
    t.kind = "msvc";
    t.task = "msvc_sdk";
    t.cc = t.cxx = dsl::Value::Generated("sdk#0", "tree/bin/clang-cl");
    t.ar = dsl::Value::Generated("sdk#0", "tree/bin/llvm-lib");
    t.link = dsl::Value::Generated("sdk#0", "tree/bin/lld-link");
    t.incpaths = {dsl::Value::Generated("sdk#0", "tree/VC/include"), dsl::Value::Generated("sdk#0", "tree/Windows Kits/10/Include/ucrt")};
    t.libpaths = {dsl::Value::Generated("sdk#0", "tree/VC/lib/x64")};
    e.task_toolchain = t;
    auto p = ToWire(e);
    ASSERT_TRUE(p.TaskToolchain);
    EXPECT_FALSE(p.TaskToolchain->Cc);
    EXPECT_FALSE(p.TaskToolchain->Cxx);
    EXPECT_FALSE(p.TaskToolchain->Ar);
    ASSERT_TRUE(p.TaskToolchain->Cl);
    ASSERT_TRUE(p.TaskToolchain->Link);
    ASSERT_TRUE(p.TaskToolchain->Lib);
    EXPECT_EQ(std::string(p.TaskToolchain->Link->Text), "tree/bin/lld-link");
    EXPECT_EQ(p.TaskToolchain->Incpaths.size(), 2u);
    EXPECT_EQ(p.TaskToolchain->Libpaths.size(), 1u);
    auto r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<Execution>(r)) << std::get<std::string>(r);
    const auto& back = std::get<Execution>(r).task_toolchain;
    ASSERT_TRUE(back);
    EXPECT_EQ(back->kind, "msvc");
    EXPECT_TRUE(back->cc == t.cc);
    EXPECT_TRUE(back->cxx == t.cc);
    EXPECT_TRUE(back->ar == t.ar);
    ASSERT_TRUE(back->link);
    EXPECT_TRUE(*back->link == *t.link);
    ASSERT_EQ(back->incpaths.size(), 2u);
    EXPECT_TRUE(back->incpaths[1] == t.incpaths[1]);
    ASSERT_EQ(back->libpaths.size(), 1u);
    EXPECT_TRUE(back->libpaths[0] == t.libpaths[0]);
    EXPECT_FALSE(back->sysroot);
    // An msvc toolchain without its link is refused.
    p.TaskToolchain->Link = nullptr;
    EXPECT_TRUE(std::holds_alternative<std::string>(FromWire(p)));
}

// A syslib on the wire has libs or a pkg-config module, not both
// (SyslibLibs, PKGCONFIG-002).
TEST(WireDIST001, ASyslibWithLibsAndPkgconfigIsntValid) {
    pb::JobExecution p;
    auto s = gopp::make_ptr<pb::SyslibLibs>();
    s->Name = gopp::string("glib");
    s->Libs = gopp::append(gopp::slice<gopp::string>{}, gopp::string("glib-2.0"));
    s->Pkgconfig = gopp::string("glib-2.0");
    p.Syslibs = gopp::append(gopp::slice<gopp::ptr<pb::SyslibLibs>>{}, s);
    auto r = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("syslib glib"), std::string::npos) << std::get<std::string>(r);
}

TEST(WireDIST001, AnExecutionComesFromTheRunRequestAndGoesBack) {
    dsl::DeclaredJob job;
    job.kind = "cxx.compile";
    job.steps = {{"one", 1}};
    job.hosts = {"python3"};
    job.tools = {"protoc"};
    job.fields = {{"source", dsl::Value::Path("a.cpp")}};
    job.language = "c";
    job.resources.cpus = 2;
    engine::RunRequest req;
    req.job = &job;
    req.task_dir = "lib";
    req.tools = {{"protoc", engine::ToolFiles{}}};
    req.syslibs = {{"z", {"z"}}};
    req.syslib_modules = {{"glib", "glib-2.0"}};
    req.staged = {{engine::StagedKey("", "lib/lib.h"), "linux-amd64-gcc/lib/headers/lib/lib.h"},
                  {engine::StagedKey("gen#0", "gen.h"), "linux-amd64-gcc/gen/headers/gen.h"}};
    Execution e = ExecutionOf(req);
    // Only workspace files are staged by name in the execution (CXX-001):
    // a producer's files are staged where its dependency artifact says.
    EXPECT_EQ(e.staged_by_name, (std::vector<StagedByName>{{"lib/lib.h", "linux-amd64-gcc/lib/headers/lib/lib.h"}}));
    EXPECT_EQ(e.host_programs, (std::vector<HostProgram>{{"python3", {}}}));
    EXPECT_EQ(e.task_dir, "lib");
    EXPECT_EQ(e.resources.cpus, 2);

    dsl::DeclaredJob job2;
    engine::RunRequest req2;
    req2.job = &job2;
    ApplyExecution(e, job2, req2);
    EXPECT_EQ(job2.steps, job.steps);
    EXPECT_EQ(job2.hosts, job.hosts);
    EXPECT_EQ(job2.tools, job.tools);
    EXPECT_EQ(job2.language, "c");
    EXPECT_EQ(job2.resources.cpus, 2);
    EXPECT_EQ(req2.task_dir, "lib");
    EXPECT_EQ(req2.tools.count("protoc"), 1u);
    EXPECT_EQ(req2.syslibs, req.syslibs);
    EXPECT_EQ(req2.syslib_modules, req.syslib_modules);
    EXPECT_EQ(req2.staged, (std::map<std::string, std::string>{{engine::StagedKey("", "lib/lib.h"), "linux-amd64-gcc/lib/headers/lib/lib.h"}}));
}

// JobDescription.producers (IDENT-002, CMAKE-002): the producers that the
// influences name by job id, and no others.
TEST(WireIDENT002, TheProducersNamedByJobIdAreThoseOfItsCandidateKeys) {
    dsl::DeclaredJob job;
    job.kind = "cxx.compile";
    engine::RunRequest req;
    req.job = &job;
    req.producers = {{"gen#0", d(0x01)}, {"other#1", d(0x02)}};
    ident::JobInfluences inf;
    inf.candidate_headers = {"lib/a.h", "gen#0:gen/gen.h"};
    EXPECT_EQ(ProducersNamed(req, inf), (std::map<std::string, ident::Digest>{{"gen#0", d(0x01)}}));

    // A cmake.edge job: the configure job of its candidate summary, and
    // its inputs from that job's artifact.
    job.kind = "cmake.edge";
    job.fields = {{"srcdir", dsl::Value::Path("src")}, {"configured", dsl::Value::Generated("cfg#2", "build/")}};
    req.producers["cfg#2"] = d(0x03);
    inf.candidate_headers = {"12 candidates abcd"};
    EXPECT_EQ(ProducersNamed(req, inf), (std::map<std::string, ident::Digest>{{"cfg#2", d(0x03)}}));
}

// CACHE-INV-004: the worker reports the influences that differ.
TEST(WireDIST001, TheMismatchNamesTheInfluencesThatDiffer) {
    auto client = rich();
    auto worker = client;
    worker.toolchain = d(0x12);
    worker.inputs[0].content = d(0x24);
    worker.hosts[0].second = d(0x47);  // python3
    worker.hosts.erase(worker.hosts.begin() + 2);  // the syslib
    worker.config_reads = {{"os", str("linux")}, {"cxx.std", str("c++26")}};  // another order: no difference
    ASSERT_NE(ident::Fingerprint(client), ident::Fingerprint(worker));
    auto diffs = Mismatch(client, worker);
    std::map<std::string, std::pair<std::string, std::string>> by;
    for (std::size_t k = 0; k < diffs.size(); ++k) {
        by[std::string(std::string_view(diffs[k]->Name))] = {std::string(std::string_view(diffs[k]->Client)), std::string(std::string_view(diffs[k]->Worker))};
    }
    EXPECT_EQ(by.size(), 4u);
    EXPECT_EQ(by["toolchain"], std::pair(ident::Hex(d(0x11)), ident::Hex(d(0x12))));
    EXPECT_EQ(by["input lib/a.cpp"], std::pair(ident::Hex(d(0x22)), ident::Hex(d(0x24))));
    EXPECT_EQ(by["host python3"], std::pair(ident::Hex(d(0x44)), ident::Hex(d(0x47))));
    EXPECT_EQ(by["host syslib.openssl/ssl"], std::pair(ident::Hex(d(0x46)), std::string("(none)")));
}

TEST(WireDIST001, EqualInfluencesHaveNoDifference) {
    auto a = rich();
    auto b = a;
    std::reverse(b.inputs.begin(), b.inputs.end());  // any order (IDENT-001)
    std::reverse(b.hosts.begin(), b.hosts.end());
    EXPECT_EQ(ident::Fingerprint(a), ident::Fingerprint(b));
    EXPECT_TRUE(ident::DiffInfluences(a, b).empty());
    std::swap(b.params[0], b.params[1]);  // params are ordered
    EXPECT_NE(ident::Fingerprint(a), ident::Fingerprint(b));
    auto diffs = ident::DiffInfluences(a, b);
    ASSERT_EQ(diffs.size(), 1u);
    EXPECT_EQ(diffs[0].name, "param order");
}

// ---- DIST-005

TEST(WireDIST005, IdentitiesInsideTheNixEnvironmentGoByStorePathAndKeepTheFingerprint) {
    auto j = rich();
    j.store_hosts = {{"cmake", {"9w3fk2-cmake-3.30.5", "bin/cmake"}},
                     {"system:/bin/sh", {"aaaa-bash-5.3", "bin/bash"}},
                     {"syslib.zlib/z", {"bbbb-zlib-1.3", "lib/libz.so.1.3"}}};
    j.hosts.erase(j.hosts.begin() + 1);  // /bin/sh is in the store now
    auto p = ToWire(j);
    ASSERT_EQ(p.Hosts.size(), 2u);
    bool cmake = false;
    for (const auto& h : p.Hosts) {
        if (std::string(std::string_view(h->Name)) != "cmake") continue;
        cmake = true;
        ASSERT_TRUE(h->StorePath);
        EXPECT_EQ(std::string(std::string_view(h->StorePath->StorePath)), "9w3fk2-cmake-3.30.5");
        EXPECT_EQ(std::string(std::string_view(h->StorePath->Path)), "bin/cmake");
        EXPECT_FALSE(h->Digest);
    }
    EXPECT_TRUE(cmake);
    ASSERT_EQ(p.SystemPrograms.size(), 1u);
    EXPECT_TRUE(p.SystemPrograms[0]->StorePath);
    ASSERT_EQ(p.Syslibs.size(), 2u);
    auto back = roundTrip(j);
    EXPECT_EQ(ident::Hex(ident::Fingerprint(back)), ident::Hex(ident::Fingerprint(j)));
    EXPECT_TRUE(ident::DiffInfluences(j, back).empty());
    EXPECT_EQ(back.store_hosts.size(), 3u);
    // Another store path is another fingerprint, and the mismatch names it.
    auto other = j;
    other.store_hosts[0].second.store_path = "zzzzzz-cmake-3.31.0";
    EXPECT_NE(ident::Fingerprint(other), ident::Fingerprint(j));
    auto m = Mismatch(j, other);
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(m[0]->Name)), "host cmake");
    EXPECT_EQ(std::string(std::string_view(m[0]->Client)), "/nix/store/9w3fk2-cmake-3.30.5/bin/cmake");
}

TEST(WireDIST005, WithoutIdentitiesInsideANixEnvironmentTheFingerprintIsAsBefore) {
    auto j = rich();
    auto before = ident::Fingerprint(j);
    j.store_hosts.clear();
    EXPECT_EQ(ident::Fingerprint(j), before);
}

TEST(WireDIST005, TheNixEnvironmentAndTheJobsNeedForItGoThroughTheWire) {
    ident::NixEnvironment e;
    e.variables = {{"NIX_CFLAGS_COMPILE", "-O2"}, {"PATH", "/nix/store/x/bin"}};
    e.closure = {{"aaaa-cmake-3.30.5", 1000}, {"bbbb-ninja-1.12.1", 2000}};
    e.os = "linux";
    e.arch = "amd64";
    e.identity = ident::NixEnvironmentIdentity(e);
    auto p = ToWire(e);
    auto back = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<ident::NixEnvironment>(back));
    const auto& b = std::get<ident::NixEnvironment>(back);
    EXPECT_EQ(b.identity, e.identity);
    EXPECT_EQ(b.variables, e.variables);
    EXPECT_EQ(b.closure, e.closure);
    EXPECT_EQ(b.os, "linux");
    EXPECT_EQ(b.arch, "amd64");
    Description desc;
    desc.name = "proj cmake proj";
    desc.influences = rich();
    desc.nix_environment = e.identity;
    auto wire = ToWire(desc);
    EXPECT_EQ(wire.NixEnvironment.size(), 32u);
    auto d2 = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(d2)) << std::get<std::string>(d2);
    EXPECT_EQ(std::get<Description>(d2).nix_environment, e.identity);
    desc.nix_environment.reset();
    EXPECT_EQ(ToWire(desc).NixEnvironment.size(), 0u);
}

// A job in an image names it and its digest (SANDBOX-008): through the
// wire, and to the worker's run request, whose fingerprint covers the
// digest as the client's did.
TEST(WireSANDBOX008, TheImageOfAJobGoesThroughTheWireToTheWorkersRequest) {
    Description desc;
    desc.name = "test@py-env job report.txt";
    desc.influences = rich();
    ident::Digest image{};
    image.fill(0x1a);
    DependencyArtifact root{image, ident::Digest{}, ident::Hex(image), std::nullopt};
    desc.execution.dependencies.push_back(root);
    desc.root = root;
    desc.root_digest = "sha256:" + std::string(64, 'c');
    desc.influences.root = desc.root_digest;
    auto wire = ToWire(desc);
    ASSERT_TRUE(wire.Root);
    EXPECT_EQ(wire.RootDigest.size(), 32u);
    auto back = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(back)) << std::get<std::string>(back);
    const Description& d = std::get<Description>(back);
    ASSERT_TRUE(d.root);
    EXPECT_EQ(d.root->producer, image);
    EXPECT_EQ(d.root_digest, desc.root_digest);
    EXPECT_EQ(d.influences.root, desc.root_digest);
    EXPECT_EQ(ident::Fingerprint(d.influences), ident::Fingerprint(desc.influences));
    auto prepared = PrepareJob(d, "");
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<WorkerJob>>(prepared)) << std::get<std::string>(prepared);
    const auto& req = std::get<std::unique_ptr<WorkerJob>>(prepared)->req;
    ASSERT_TRUE(req.root);
    EXPECT_EQ(req.root->known_digest, desc.root_digest);
    EXPECT_EQ(req.producers.at(req.root->archive.producer), image);
    // A job without one has none.
    desc.root.reset();
    desc.root_digest.clear();
    auto plain = FromWire(ToWire(desc));
    ASSERT_TRUE(std::holds_alternative<Description>(plain));
    EXPECT_FALSE(std::get<Description>(plain).root);
}

// The C/C++ toolchain the client found inside the image goes with the job
// (JobDescription.root_toolchain) to the worker's run request, which uses
// those drivers; a job in an image without one says it has none.
TEST(WireSANDBOX008, TheToolchainFoundInsideTheImageGoesToTheWorkersRequest) {
    Description desc;
    desc.name = "ext@py-env cxx.compile ext.o";
    desc.influences = rich();
    ident::Digest image{};
    image.fill(0x1b);
    desc.root = DependencyArtifact{image, ident::Digest{}, ident::Hex(image), std::nullopt};
    desc.root_digest = "sha256:" + std::string(64, 'd');
    desc.influences.root = desc.root_digest;
    desc.root_toolchain = engine::RootDrivers{"gcc", "/opt/gcc13/bin/gcc", "/opt/gcc13/bin/g++", "/usr/bin/ar"};
    auto wire = ToWire(desc);
    ASSERT_TRUE(wire.RootToolchain);
    auto back = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(back)) << std::get<std::string>(back);
    const Description& d = std::get<Description>(back);
    ASSERT_TRUE(d.root_toolchain);
    EXPECT_EQ(*d.root_toolchain, *desc.root_toolchain);
    auto prepared = PrepareJob(d, "");
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<WorkerJob>>(prepared)) << std::get<std::string>(prepared);
    const auto& req = std::get<std::unique_ptr<WorkerJob>>(prepared)->req;
    EXPECT_TRUE(req.root_toolchain_given);
    ASSERT_TRUE(req.root_toolchain);
    EXPECT_EQ(*req.root_toolchain, *desc.root_toolchain);
    // Without one: given, and none.
    desc.root_toolchain.reset();
    auto none = FromWire(ToWire(desc));
    ASSERT_TRUE(std::holds_alternative<Description>(none));
    EXPECT_FALSE(std::get<Description>(none).root_toolchain);
    auto preparedNone = PrepareJob(std::get<Description>(none), "");
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<WorkerJob>>(preparedNone));
    EXPECT_TRUE(std::get<std::unique_ptr<WorkerJob>>(preparedNone)->req.root_toolchain_given);
    EXPECT_FALSE(std::get<std::unique_ptr<WorkerJob>>(preparedNone)->req.root_toolchain);
    // A root toolchain without a root isn't valid.
    desc.root.reset();
    desc.root_digest.clear();
    auto p = ToWire(desc);
    p.RootToolchain = gopp::make_ptr<pb::RootToolchain>();
    auto bad = FromWire(p);
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_NE(std::get<std::string>(bad).find("root_toolchain but no root"), std::string::npos);
}

TEST(WireDIST005, S14_TheNixToolchainFlagGoesThroughTheWire) {
    Description desc;
    desc.name = "lib cxx.compile lib/a.o";
    desc.influences = rich();
    desc.nix_environment = ident::Digest{};
    desc.nix_environment->fill(0x0e);
    EXPECT_FALSE(ToWire(desc).NixToolchain);
    desc.nix_toolchain = true;
    auto wire = ToWire(desc);
    EXPECT_TRUE(wire.NixToolchain);
    auto back = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(back)) << std::get<std::string>(back);
    EXPECT_TRUE(std::get<Description>(back).nix_toolchain);
    EXPECT_EQ(std::get<Description>(back).nix_environment, desc.nix_environment);
}

// The capabilities its rule grants a job go through the wire, and keep its
// fingerprint (SANDBOX-004, JobInfluences.caps).
TEST(WireSANDBOX004, TheCapabilitiesGoThroughTheWireAndKeepTheFingerprint) {
    auto j = rich();
    j.caps = {"network"};
    auto p = ToWire(j);
    ASSERT_EQ(p.Caps.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(p.Caps[0])), "network");
    auto back = roundTrip(j);
    EXPECT_EQ(back.caps, j.caps);
    EXPECT_EQ(ident::Hex(ident::Fingerprint(back)), ident::Hex(ident::Fingerprint(j)));
    EXPECT_NE(ident::Hex(ident::Fingerprint(back)), ident::Hex(ident::Fingerprint(rich())));
    // A worker that lost them would name the difference (CACHE-INV-004).
    auto lost = back;
    lost.caps.clear();
    auto diff = ident::DiffInfluences(j, lost);
    ASSERT_EQ(diff.size(), 1u);
    EXPECT_EQ(diff[0].name, "capability network");
}

TEST(WireSANDBOX004, WithoutCapabilitiesNoneAreOnTheWire) {
    auto p = ToWire(rich());
    EXPECT_EQ(p.Caps.size(), 0u);
    EXPECT_TRUE(roundTrip(rich()).caps.empty());
}

// "No message is larger than 16 MiB; senders batch below it" (DIST-004): a
// heartbeat whose digests and store paths would make it larger is sent as
// several, each below the limit, together listing every one.
TEST(WireDIST004, AHeartbeatOverTheLimitIsSplitBelowIt) {
    pb::Heartbeat h;
    h.FreeCpus = 3;
    h.FreeMemory = 1000;
    std::vector<std::string> added, removed, paths;
    for (int k = 0; k < 40; ++k) {
        added.push_back(std::string(32, static_cast<char>(k)));
        removed.push_back(std::string(32, static_cast<char>(100 + k)));
        paths.push_back(std::format("/nix/store/{:032}-p", k));
    }
    auto b = [](const std::string& s) {
        auto out = gopp::slice<gopp::byte>::make(s.size());
        std::memcpy(out.data(), s.data(), s.size());
        return out;
    };
    for (const auto& d : added) h.Added = gopp::append(std::move(h.Added), b(d));
    for (const auto& d : removed) h.Removed = gopp::append(std::move(h.Removed), b(d));
    for (const auto& p : paths) h.StorePathsAdded = gopp::append(std::move(h.StorePathsAdded), gopp::string(p));
    constexpr std::size_t limit = 300;
    auto events = SplitHeartbeat(h, limit);
    ASSERT_GT(events.size(), 1u);
    std::vector<std::string> gotAdded, gotRemoved, gotPaths;
    for (const auto& e : events) {
        EXPECT_LE(static_cast<std::size_t>(gopp::proto::Size(e)), limit);
        ASSERT_TRUE(e.Heartbeat);
        EXPECT_EQ(e.Heartbeat->FreeCpus, 3u);
        EXPECT_EQ(e.Heartbeat->FreeMemory, 1000u);
        for (const auto& d : e.Heartbeat->Added) gotAdded.emplace_back(reinterpret_cast<const char*>(d.data()), d.size());
        for (const auto& d : e.Heartbeat->Removed) gotRemoved.emplace_back(reinterpret_cast<const char*>(d.data()), d.size());
        for (const auto& p : e.Heartbeat->StorePathsAdded) gotPaths.emplace_back(std::string_view(p));
    }
    EXPECT_EQ(gotAdded, added);
    EXPECT_EQ(gotRemoved, removed);
    EXPECT_EQ(gotPaths, paths);
    // One that fits stays one message.
    pb::Heartbeat small;
    small.FreeCpus = 1;
    small.Added = gopp::append(std::move(small.Added), b(added[0]));
    auto one = SplitHeartbeat(small);
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0].Heartbeat->Added.size(), 1u);
}

// A plain job with candidates and a depfile reaches a worker through its
// influences: the candidates as candidate headers, the depfile as the
// pseudo-argument after its command (IDENT-002).
TEST(WireIDENT002, AWorkerRebuildsAPlainJobsCandidatesAndDepfile) {
    Description desc;
    desc.name = "api@linux-amd64-gcc job gen/api.txt";
    desc.is_compile = true;
    desc.producers = {{"gen#0", d(0x01)}};
    ident::JobInfluences& inf = desc.influences;
    inf.kind = "job";
    inf.target_os = "linux";
    inf.target_arch = "amd64";
    ident::FileId api;
    api.path = "rules/api.proto";
    api.content = d(0x02);
    inf.inputs.push_back(api);
    inf.candidate_headers = {"rules/proto/common.proto", "gen#0:gen/x.proto"};
    inf.run = {ident::Arg{{ident::ArgPart::Kind::text, "sh", {}}}, ident::Arg{{ident::ArgPart::Kind::text, engine::DepfileMarker + "gen/deps.d", {}}}};
    inf.outputs = {"gen/api.txt"};
    auto prepared = PrepareJob(desc, "gcc");
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<WorkerJob>>(prepared)) << std::get<std::string>(prepared);
    const dsl::DeclaredJob& job = std::get<std::unique_ptr<WorkerJob>>(prepared)->job;
    EXPECT_EQ(job.depfile, "gen/deps.d");
    ASSERT_EQ(job.run.size(), 1u);
    ASSERT_EQ(job.inputs.size(), 1u);
    EXPECT_EQ(job.inputs[0].text, "rules/api.proto");
    ASSERT_EQ(job.candidates.size(), 2u);
    EXPECT_EQ(job.candidates[0].text, "rules/proto/common.proto");
    EXPECT_TRUE(job.candidates[0].producer.empty());
    EXPECT_EQ(job.candidates[1].producer, "gen#0");
    EXPECT_EQ(job.candidates[1].text, "gen/x.proto");

    // A candidate whose producer the description doesn't map fails.
    inf.candidate_headers = {"other#3:gen/y.proto"};
    auto failed = PrepareJob(desc, "gcc");
    ASSERT_TRUE(std::holds_alternative<std::string>(failed));
    EXPECT_NE(std::get<std::string>(failed).find("the candidate \"other#3:gen/y.proto\""), std::string::npos);
}

// The identities the scheduler chose of the toolchains a job uses go with
// its description, in order (JobDescription.toolchains, DIST-001 rule 10);
// one that isn't a digest isn't valid.
TEST(WireDIST001, TheChosenToolchainIdentitiesGoWithTheDescription) {
    Description desc;
    desc.name = "tool rust.build tool";
    desc.influences = rich();
    ident::Digest cxx{}, rust{};
    cxx.fill(0xa1);
    rust.fill(0xb2);
    desc.toolchains = {cxx, rust};
    auto wire = ToWire(desc);
    ASSERT_EQ(wire.Toolchains.size(), 2u);
    auto back = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(back)) << std::get<std::string>(back);
    EXPECT_EQ(std::get<Description>(back).toolchains, (std::vector<ident::Digest>{cxx, rust}));
    wire.Toolchains[1] = wire.Toolchains[1].Sub(0, 31);
    auto bad = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_NE(std::get<std::string>(bad).find("toolchains"), std::string::npos) << std::get<std::string>(bad);
}

// The hosts whose credentials a download job needs go outside the
// fingerprint, never a value (DOWNLOAD-003 rule 7).
TEST(WireDOWNLOAD003, TheCredentialHostsGoWithTheDescriptionOutsideTheFingerprint) {
    Description desc;
    desc.name = "web npm.packages";
    desc.influences = rich();
    desc.credential_hosts = {"npm.example.com", "registry.example.com:8443"};
    auto wire = ToWire(desc);
    ASSERT_EQ(wire.CredentialHosts.size(), 2u);
    auto back = FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<Description>(back)) << std::get<std::string>(back);
    EXPECT_EQ(std::get<Description>(back).credential_hosts, desc.credential_hosts);
    Description without = desc;
    without.credential_hosts.clear();
    EXPECT_EQ(ident::Fingerprint(std::get<Description>(back).influences), ident::Fingerprint(without.influences));
}
