// End-to-end tests of C++20 named modules in rule.cxx.library and
// rule.cxx.executable (CXX-006): cxx.scan jobs, compiles created in module
// order, the modules artifact and its errors.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <sstream>


using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}
)";

const char* netBuild = R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
}
)";

const char* appBuild = R"(task app {
  use rule.cxx.executable
  requires    = [net]
  cxx.modules = true
  cxx.sources = ["main.cpp"]
}
)";

const std::string net = "net@linux-amd64-gcc";
const std::string app = "app@linux-amd64-gcc";

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// Whether g++ on PATH, which the configuration's toolchain is, supports
// C++20 modules and their scanner: gcc 14 or later (CXX-006).
bool moduleCapableGcc() {
    auto v = jolt::ident::Output({"g++", "-dumpversion"});
    if (!v) return false;
    try {
        return std::stoi(*v) >= 14;
    } catch (...) {
        return false;
    }
}

// Every file below the roots, with its content and modification time; the
// toolchains a lookup discovers aside (ENGINE-009 rule 15).
std::map<std::string, std::string> snapshot(const std::vector<std::string>& roots) {
    std::map<std::string, std::string> out;
    for (const auto& root : roots) {
        for (const auto& rel : WalkTree(root)) {
            std::string p = Join(root, rel);
            if (IsRegular(p) && p.find("/toolchains/") == std::string::npos) out[p] = ReadFile(p) + "@" + std::to_string(ModTime(p));
        }
    }
    return out;
}

// ENGINE-009-S22's and S23's task.
const char* greetBuild = R"(task app {
  use rule.cxx.executable
  cxx.modules = true
  cxx.sources = ["greet.cppm", "main.cpp"]
}
)";

class CxxModulesTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++") || !moduleCapableGcc()) GTEST_SKIP() << "g++ on PATH doesn't support C++20 modules (gcc 14 or later)";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "cxxmodules-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        setUpWorkspace(ws);
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    static void writeIn(const std::string& root, const std::string& rel, const std::string& text) {
        WriteFile(Join(root, rel), text);
    }
    void write(const std::string& rel, const std::string& text) { writeIn(ws, rel, text); }

    // The Background of CXX-006, and the app of S02.
    static void setUpWorkspace(const std::string& root) {
        writeIn(root, "jolt.workspace", workspaceText);
        writeIn(root, "net/jolt.build", netBuild);
        writeIn(root, "net/net.cppm", "export module net;\nexport int port() { return 80; }\n");
        writeIn(root, "net/socket.cpp", "module net;\nint sock() { return port() + 1; }\n");
        writeIn(root, "net/util.cpp", "int util() { return 2; }\n");
        writeIn(root, "app/jolt.build", appBuild);
        writeIn(root, "app/main.cpp", "import net;\nint main() { return port() == 80 ? 0 : 1; }\n");
    }

    SessionResult runIn(const std::string& root, const std::string& cacheDir, std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = root;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = true) { return runIn(ws, cache, std::move(requests), jobs); }

    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const InstanceInfo* i, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
        return out;
    }
    // The job of an instance whose first output is this.
    static const jolt::dsl::DeclaredJob* job(const InstanceInfo* i, const std::string& kind, const std::string& output) {
        for (const auto* j : jobs(i, kind)) {
            if (!j->outputs.empty() && j->outputs.front() == output) return j;
        }
        return nullptr;
    }
    // A job's fingerprint, once it ran or hit.
    static std::string fingerprint(const InstanceInfo* i, const std::string& kind, const std::string& output) {
        if (!i) return {};
        for (std::size_t k = 0; k < i->jobs.size(); ++k) {
            const auto& j = i->jobs[k];
            if (j.kind == kind && !j.outputs.empty() && j.outputs.front() == output) return k < i->fingerprints.size() ? i->fingerprints[k] : std::string();
        }
        return {};
    }
    // The executed job (ENGINE-006's name: <instance> <kind> <first output>).
    static const JobInfo* ran(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name && j.state == State::succeeded) return &j;
        }
        return nullptr;
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(" " + kind + " ") != std::string::npos) ++n;
        }
        return n;
    }
    // Every generated path a job's command and files name, as producer:path.
    static std::vector<std::string> generated(const jolt::dsl::DeclaredJob& j) {
        std::vector<std::string> out;
        auto add = [&](const jolt::dsl::Value& v) {
            for (const auto& seg : v.segments) {
                if (seg.kind == jolt::dsl::Segment::Kind::path && !seg.producer.empty()) out.push_back(seg.producer + ":" + seg.text);
            }
        };
        for (const auto& a : j.run) add(a);
        for (const auto& [name, lines] : j.files) {
            for (const auto& l : lines) add(l);
        }
        return out;
    }
    static std::string lines(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& [name, ls] : j.files) {
            for (const auto& l : ls) {
                for (const auto& seg : l.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
                s += "\n";
            }
        }
        return s;
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
};

class CxxModulesIntegrationTest : public CxxModulesTest {};

}  // namespace

TEST_F(CxxModulesTest, CXX006_S01_SourcesAreScannedAndCompiledInModuleOrder) {
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* i = instance(r, net);
    ASSERT_NE(i, nullptr);
    auto scans = jobs(i, "cxx.scan");
    ASSERT_EQ(scans.size(), 3u);
    std::vector<std::string> sources;
    for (const auto* s : scans) sources.push_back(s->fields.at("source").text);
    EXPECT_EQ(sources, (std::vector<std::string>{"net/net.cppm", "net/socket.cpp", "net/util.cpp"}));
    EXPECT_EQ(ranOfKind(r, "cxx.scan"), 3u) << printed;

    const JobInfo* iface = ran(r, net + " cxx.compile net.cppm.o");
    const JobInfo* socket = ran(r, net + " cxx.compile socket.cpp.o");
    const JobInfo* util = ran(r, net + " cxx.compile util.cpp.o");
    ASSERT_TRUE(iface && socket && util) << printed;
    EXPECT_GT(socket->started, iface->finished);
    // util.cpp imports nothing: its compile reads no other compile's output.
    const auto* utilJob = job(i, "cxx.compile", "util.cpp.o");
    ASSERT_NE(utilJob, nullptr);
    EXPECT_TRUE(generated(*utilJob).empty()) << lines(*utilJob);
    // The modules artifact: net is provided by the compile of net.cppm,
    // which writes its BMI.
    const auto* ifaceJob = job(i, "cxx.compile", "net.cppm.o");
    ASSERT_NE(ifaceJob, nullptr);
    EXPECT_EQ(ifaceJob->outputs, (std::vector<std::string>{"net.cppm.o", "net.gcm"}));
    EXPECT_EQ(lines(*ifaceJob), "net <out>/net.gcm\n");
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/net/modules/net.cppm.ddi")));
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/net/archive/libnet.a")));
    // socket.cpp gets the BMI of net.
    const auto* socketJob = job(i, "cxx.compile", "socket.cpp.o");
    ASSERT_NE(socketJob, nullptr);
    EXPECT_EQ(generated(*socketJob), (std::vector<std::string>{ifaceJob->id + ":net.gcm"}));
    EXPECT_NE(args(*socketJob).find("-fmodules-ts -fmodule-mapper=<tmp>/module.map -gno-record-gcc-switches"), std::string::npos) << args(*socketJob);
}

// Before its cxx.scan jobs have run, jolt inspect -v follows each of them
// with "(created when <it> runs)" and shows no compile of their sources.
// No job runs (ENGINE-009 rules 15, 16).
TEST_F(CxxModulesTest, ENGINE009_S23_BeforeTheCxxScanJobsHaveRunInspectSaysWhenTheirCompilesAreCreated) {
    write("app/jolt.build", greetBuild);
    write("app/greet.cppm", "export module greet;\nexport int greet() { return 0; }\n");
    write("app/main.cpp", "import greet;\nint main() { return greet(); }\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "app", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    std::size_t scans = 0;
    for (const auto& j : r.inspection->jobs) {
        EXPECT_NE(j.kind, "cxx.compile") << j.name;
        EXPECT_FALSE(j.created_by) << j.name;
        EXPECT_EQ(j.creates_when_run, j.kind == "cxx.scan") << j.name;
        if (j.kind == "cxx.scan") ++scans;
    }
    EXPECT_EQ(scans, 2u);
    for (const auto& rel : WalkTree(Join(cache, "artifacts"))) EXPECT_FALSE(IsRegular(Join(cache, "artifacts", rel))) << rel;
}

// Once the build has run them, jolt inspect -v follows each cxx.scan job
// with the compile of its source, created from the scans' results in the
// local cache and marked as created by it; at the debug level the
// compiles and the link have the build's fingerprints. A task whose
// sources import a dependency's module gets its compile once the
// dependency's are known the same way. No job runs, and the local cache
// doesn't change (ENGINE-009 rules 15, 16).
TEST_F(CxxModulesTest, ENGINE009_S22_TheCompilesThatCxxScanJobsCreatedAreShownFromTheirCachedResults) {
    write("app/jolt.build", greetBuild);
    write("app/greet.cppm", "export module greet;\nexport int greet() { return 0; }\n");
    write("app/main.cpp", "import greet;\nint main() { return greet(); }\n");
    auto built = run({"app"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    std::map<std::string, std::string> fingerprints;  // of the compiles and the link, by first output
    {
        const auto* i = instance(built, app);
        ASSERT_TRUE(i);
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            const auto& j = i->jobs[k];
            if (j.kind == "cxx.compile" || j.kind == "cxx.link") fingerprints[j.outputs.front()] = i->fingerprints[k];
        }
    }
    ASSERT_EQ(fingerprints.size(), 3u);
    const auto snap = snapshot({cache, Join(ws, ".jolt")});
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "app", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    const auto& jobs = r.inspection->jobs;
    for (const char* source : {"greet.cppm", "main.cpp"}) {
        std::size_t at = jobs.size();
        for (std::size_t k = 0; k < jobs.size(); ++k) {
            if (jobs[k].kind == "cxx.scan" && jobs[k].name.find(source) != std::string::npos) at = k;
        }
        ASSERT_LT(at + 1, jobs.size()) << source;
        EXPECT_FALSE(jobs[at].creates_when_run);
        EXPECT_EQ(jobs[at + 1].name, app + " cxx.compile " + source + ".o");
        EXPECT_EQ(jobs[at + 1].created_by, std::optional<std::string>(jobs[at].name));
    }
    auto d = InspectTask(o, "app", InspectLevel::debug);
    ASSERT_EQ(d.exit_code, 0);
    std::size_t seen = 0;
    for (const auto& j : d.inspection->jobs) {
        if (j.kind != "cxx.compile" && j.kind != "cxx.link") continue;
        ++seen;
        ASSERT_TRUE(j.fingerprint) << j.name;
        EXPECT_EQ(*j.fingerprint, fingerprints[j.outputs.front()]) << j.name;
        EXPECT_TRUE(j.cached) << j.name;
    }
    EXPECT_EQ(seen, 3u);
    EXPECT_EQ(snapshot({cache, Join(ws, ".jolt")}), snap);

    // A task that imports a dependency's module: net's compiles are made
    // first, from their scans' results, so that main.cpp's gets net's BMI.
    write("app/jolt.build", appBuild);
    write("app/main.cpp", "import net;\nint main() { return port() == 80 ? 0 : 1; }\n");
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    r = InspectTask(o, "app", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0);
    bool compiled = false;
    for (const auto& j : r.inspection->jobs) {
        EXPECT_FALSE(j.creates_when_run) << j.name;
        if (j.kind == "cxx.compile") {
            compiled = true;
            EXPECT_EQ(j.name, app + " cxx.compile main.cpp.o");
            EXPECT_TRUE(j.created_by && j.created_by->find("cxx.scan") != std::string::npos);
        }
    }
    EXPECT_TRUE(compiled);
}

TEST_F(CxxModulesTest, CXX006_S02_ADependentsCompileWaitsOnlyForTheModuleItImports) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* iface = ran(r, net + " cxx.compile net.cppm.o");
    const JobInfo* main = ran(r, app + " cxx.compile main.cpp.o");
    const JobInfo* archive = ran(r, net + " cxx.archive libnet.a");
    ASSERT_TRUE(iface && main && archive) << printed;
    EXPECT_GT(main->started, iface->finished);
    EXPECT_LT(main->started, archive->finished);
    // It reads net's BMI and no other output of net.
    const auto* mainJob = job(instance(r, app), "cxx.compile", "main.cpp.o");
    const auto* ifaceJob = job(instance(r, net), "cxx.compile", "net.cppm.o");
    ASSERT_TRUE(mainJob && ifaceJob);
    EXPECT_EQ(generated(*mainJob), (std::vector<std::string>{ifaceJob->id + ":net.gcm"}));
    // The link uses the archive of net.
    auto links = jobs(instance(r, app), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_NE(args(*links[0]).find("libnet.a"), std::string::npos) << args(*links[0]);
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).has_value());
}

TEST_F(CxxModulesTest, CXX006_S03_ModulePartitions) {
    write("net/net.cppm", "export module net;\nexport import :addr;\nexport int port() { return 80 + addr(); }\n");
    write("net/addr.cppm", "export module net:addr;\nexport int addr() { return 0; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "addr.cppm", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* iface = ran(r, net + " cxx.compile net.cppm.o");
    const JobInfo* part = ran(r, net + " cxx.compile addr.cppm.o");
    ASSERT_TRUE(iface && part) << printed;
    EXPECT_GT(iface->started, part->finished);
    const auto* partJob = job(instance(r, net), "cxx.compile", "addr.cppm.o");
    ASSERT_NE(partJob, nullptr);
    EXPECT_EQ(partJob->outputs, (std::vector<std::string>{"addr.cppm.o", "net-addr.gcm"}));
    // main.cpp gets the partition's BMI too, which net's interface imports.
    const auto* mainJob = job(instance(r, app), "cxx.compile", "main.cpp.o");
    ASSERT_NE(mainJob, nullptr);
    EXPECT_NE(lines(*mainJob).find("net:addr "), std::string::npos) << lines(*mainJob);
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).has_value());
}

TEST_F(CxxModulesTest, CXX006_S03_ImplementationPartitionsAndUnits) {
    write("net/net.cppm", "export module net;\nimport :detail;\nexport int port() { return detail(); }\n");
    write("net/detail.cpp", "module net:detail;\nint detail() { return 80; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "detail.cpp", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* iface = ran(r, net + " cxx.compile net.cppm.o");
    const JobInfo* detail = ran(r, net + " cxx.compile detail.cpp.o");
    ASSERT_TRUE(iface && detail) << printed;
    EXPECT_GT(iface->started, detail->finished);
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).has_value());
}

TEST_F(CxxModulesTest, CXX006_S04_AnUnchangedSourceIsntScannedAgain) {
    ASSERT_EQ(run({"net"}).exit_code, 0) << printed;
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.scan"), 0u) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.compile"), 0u) << printed;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/net/archive/libnet.a")));
}

TEST_F(CxxModulesTest, CXX006_S05_AChangedInterfaceRecompilesItsImporters) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    write("net/net.cppm", "export module net;\nexport int port() { return 80; }\nexport int other() { return 1; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, net + " cxx.compile net.cppm.o")) << printed;
    EXPECT_TRUE(ran(r, net + " cxx.compile socket.cpp.o")) << printed;
    EXPECT_TRUE(ran(r, app + " cxx.compile main.cpp.o")) << printed;
    EXPECT_FALSE(ran(r, net + " cxx.compile util.cpp.o")) << printed;
    for (auto [inst, out] : {std::pair{net, "net.cppm.o"}, std::pair{net, "socket.cpp.o"}, std::pair{app, "main.cpp.o"}}) {
        std::string before = fingerprint(instance(first, inst), "cxx.compile", out);
        std::string after = fingerprint(instance(r, inst), "cxx.compile", out);
        EXPECT_FALSE(before.empty()) << out;
        EXPECT_NE(before, after) << out;
    }
    EXPECT_EQ(fingerprint(instance(first, net), "cxx.compile", "util.cpp.o"), fingerprint(instance(r, net), "cxx.compile", "util.cpp.o"));
}

TEST_F(CxxModulesTest, CXX006_S06_ImportingAnUnknownModuleFails) {
    write("net/util.cpp", "import missing;\nint util() { return 2; }\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("\"net/util.cpp\""), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"missing\""), std::string::npos) << e;
    // After its scan, the compile of util.cpp fails, and only it.
    EXPECT_TRUE(ran(r, net + " cxx.scan util.cpp.ddi")) << printed;
    EXPECT_FALSE(ran(r, net + " cxx.compile util.cpp.o")) << printed;
    EXPECT_EQ(r.errors.size(), 1u) << e;
}

TEST_F(CxxModulesTest, CXX006_S07_TwoSourcesProvidingTheSameModuleFail) {
    write("net/other.cppm", "export module net;\nexport int other() { return 1; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "other.cppm", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("the module \"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"net/net.cppm\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"net/other.cppm\""), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "cxx.compile"), 0u) << printed;
}

TEST_F(CxxModulesTest, CXX006_S07_ADependencysModuleProvidedAgainFails) {
    write("app/net.cppm", "export module net;\nexport int port() { return 1; }\n");
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [net]
  cxx.modules = true
  cxx.sources = ["net.cppm", "main.cpp"]
}
)");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("\"net/net.cppm\" of the task \"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"app/net.cppm\" of the task \"app\""), std::string::npos) << e;
}

TEST_F(CxxModulesTest, CXX006_S08_AnImportCycleFails) {
    write("net/a.cppm", "export module a;\nimport b;\nexport int fa() { return 1; }\n");
    write("net/b.cppm", "export module b;\nimport a;\nexport int fb() { return 2; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "a.cppm", "b.cppm", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("cycle"), std::string::npos) << e;
    for (const char* s : {"\"a\" (net/a.cppm)", "\"b\" (net/b.cppm)"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(ranOfKind(r, "cxx.compile"), 0u) << printed;
}

TEST_F(CxxModulesTest, CXX006_S09_HeaderUnitsAndTheStdModuleArentSupportedYet) {
    for (auto [import, named] : {std::pair{"import <vector>;", "<vector>"}, std::pair{"import std;", "std"}, std::pair{"import \"util.h\";", "\"util.h\""}}) {
        write("net/util.h", "int util();\n");
        write("net/util.cpp", std::string(import) + "\nint util() { return 2; }\n");
        auto r = run({"net"});
        EXPECT_EQ(r.exit_code, 1) << import << "\n" << printed;
        std::string e = errors(r);
        EXPECT_NE(e.find(net + " cxx.scan util.cpp.ddi"), std::string::npos) << import << "\n" << e;
        EXPECT_NE(e.find("imports " + std::string(named) + ","), std::string::npos) << import << "\n" << e;
    }
}

TEST_F(CxxModulesTest, CXX006_S10_MsvcIsntSupportedWithModules) {
    auto r = run({"net@windows-amd64-msvc"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("the task \"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"windows-amd64-msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("the toolchain \"msvc\""), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(CxxModulesTest, CXX006_S11_ModulesNeedCxx20OrLater) {
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.std     = "c++17"
  cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"net"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("the task \"net\""), std::string::npos) << e;
    EXPECT_NE(e.find("cxx.std"), std::string::npos) << e;
    EXPECT_NE(e.find("\"c++17\""), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(CxxModulesTest, CXX006_S12_ImportingAModuleBuiltWithAnotherStandardFails) {
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.std     = "c++23"
  cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
}
)");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const char* s : {"\"app/main.cpp\"", "the task \"app\"", "the module \"net\"", "the dependency \"net\"", "\"c++23\"", "\"c++20\""}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(ran(r, app + " cxx.compile main.cpp.o")) << printed;
}

TEST_F(CxxModulesTest, CXX006_S13_WithoutModulesNothingIsScanned) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n");
    write("lib/a.cpp", "int a() { return 1; }\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.scan").empty());
    EXPECT_EQ(ranOfKind(r, "cxx.scan"), 0u);
    EXPECT_EQ(jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile").size(), 1u);
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "modules") << j.name;
}

// The objects, archives and executables are the same in another workspace
// (CXX-006, CXX-001).
TEST_F(CxxModulesIntegrationTest, CXX006_OutputsAreByteIdenticalAcrossWorkspaces) {
    auto r = run({"app", "net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string other = Join(base, "elsewhere", "ws");
    MkdirAll(other);
    setUpWorkspace(other);
    auto r2 = runIn(other, Join(base, "cache2"), {"app", "net"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << printed;
    for (const char* f : {"net/archive/libnet.a", "app/bin/app"}) {
        std::string a = readFile(Join(ws, ".jolt/out/linux-amd64-gcc", f));
        EXPECT_FALSE(a.empty()) << f;
        EXPECT_EQ(a, readFile(Join(other, ".jolt/out/linux-amd64-gcc", f))) << f;
    }
}

// A library that imports another's module, and an executable that imports
// both, transitively through a public dependency but not a private one.
TEST_F(CxxModulesIntegrationTest, CXX006_ModulesArtifactsAreTransitiveExceptThroughPrivateDependencies) {
    write("http/jolt.build", R"(task http {
  use rule.cxx.library
  requires    = [net]
  cxx.modules = true
  cxx.sources = ["http.cppm"]
}
)");
    write("http/http.cppm", "export module http;\nimport net;\nexport int http_port() { return port(); }\n");
    write("app/main.cpp", "import http;\nimport net;\nint main() { return http_port() == port() ? 0 : 1; }\n");
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [http]
  cxx.modules = true
  cxx.sources = ["main.cpp"]
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).has_value());

    write("http/jolt.build", R"(task http {
  use rule.cxx.library
  requires    = [private net]
  cxx.modules = true
  cxx.sources = ["http.cppm"]
}
)");
    write("app/main.cpp", "import net;\nint main() { return port() == 80 ? 0 : 1; }\n");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find("imports the module \"net\", which neither the task nor a dependency it sees provides"), std::string::npos) << errors(r);
}

// With clang, if it and its scanner are on the machine (CXX-006).
TEST_F(CxxModulesIntegrationTest, CXX006_S14_ClangScansAndCompilesModules) {
    if (!jolt::testing::OnPath("clang++") || !jolt::testing::OnPath("clang-scan-deps")) GTEST_SKIP() << "clang++ or clang-scan-deps isn't on PATH";
    write("net/net.cppm", "export module net;\nexport import :addr;\nexport int port() { return 80 + addr(); }\n");
    write("net/addr.cppm", "export module net:addr;\nexport int addr() { return 0; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "addr.cppm", "socket.cpp", "util.cpp"]
}
)");
    const std::string inst = "net@linux-amd64-clang";
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.scan"), 4u) << printed;
    const JobInfo* iface = ran(r, inst + " cxx.compile net.cppm.o");
    const JobInfo* part = ran(r, inst + " cxx.compile addr.cppm.o");
    const JobInfo* socket = ran(r, inst + " cxx.compile socket.cpp.o");
    ASSERT_TRUE(iface && part && socket) << printed;
    EXPECT_GT(iface->started, part->finished);
    EXPECT_GT(socket->started, iface->finished);
    const auto* ifaceJob = job(instance(r, inst), "cxx.compile", "net.cppm.o");
    ASSERT_NE(ifaceJob, nullptr);
    EXPECT_EQ(ifaceJob->outputs, (std::vector<std::string>{"net.cppm.o", "net.pcm"}));
    EXPECT_NE(args(*ifaceJob).find("-x c++-module"), std::string::npos) << args(*ifaceJob);
    EXPECT_NE(args(*ifaceJob).find("-fmodule-output=<out>/net.pcm"), std::string::npos) << args(*ifaceJob);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-clang/net/archive/libnet.a")));
    // With -g, clang checks that the partition's source exists: an input
    // of the compile that imports it, and no violation (CXX-006 rule 5, S14).
    std::vector<std::string> inputs;
    for (const auto& v : ifaceJob->inputs) inputs.push_back(v.text);
    EXPECT_NE(std::find(inputs.begin(), inputs.end(), "net/addr.cppm"), inputs.end()) << ::testing::PrintToString(inputs);
}

// ---- A request that names a job a cxx.scan job creates (ENGINE-010 rules
// 2 and 6 to 10)

namespace {

// ENGINE-010-S05's task: src/a.cppm imports b, nothing imports c; with
// rules, a job of its own rule declares gen/version.h (S06).
const char* modsBuild = R"(task mods {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["src/a.cppm", "src/b.cppm", "src/c.cppm"]
}
)";

const std::string mods = "mods@linux-amd64-gcc";

}  // namespace

class CreatedJobRequestTest : public CxxModulesTest {
protected:
    void SetUp() override {
        CxxModulesTest::SetUp();
        if (IsSkipped()) return;
        write("mods/jolt.build", modsBuild);
        write("mods/src/a.cppm", "export module a;\nimport b;\nexport int a() { return b() + 1; }\n");
        write("mods/src/b.cppm", "export module b;\nexport int b() { return 1; }\n");
        write("mods/src/c.cppm", "export module c;\nexport int c() { return 3; }\n");
    }
    // The executed jobs of a kind, by name.
    static std::vector<const JobInfo*> ranJobs(const SessionResult& r, const std::string& kind) {
        std::vector<const JobInfo*> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.state == State::succeeded && j.name.find(" " + kind + " ") != std::string::npos) out.push_back(&j);
        }
        return out;
    }
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job" ? 1 : 0;
        return n;
    }
};

TEST_F(CreatedJobRequestTest, ENGINE010_S05_ACompileThatCxxScanCreatesIsNamedByItsOutput) {
    auto r = run({"mods@linux-amd64-gcc:src/a.cppm.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto scans = ranJobs(r, "cxx.scan");
    ASSERT_EQ(scans.size(), 3u) << printed;
    const JobInfo* a = ran(r, mods + " cxx.compile src/a.cppm.o");
    const JobInfo* b = ran(r, mods + " cxx.compile src/b.cppm.o");
    ASSERT_TRUE(a && b) << printed;
    for (const auto* s : scans) EXPECT_LT(s->finished, b->started) << s->name;
    EXPECT_LT(b->finished, a->started);
    EXPECT_FALSE(ran(r, mods + " cxx.compile src/c.cppm.o")) << printed;
    EXPECT_EQ(ranJobs(r, "cxx.compile").size(), 2u) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.archive").empty()) << printed;
    // The created job's line is shown as any executed job's (rule 10), and
    // nothing is placed in .jolt/out (rule 5).
    EXPECT_NE(printed.find("succeeded " + mods + " cxx.compile src/a.cppm.o"), std::string::npos) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/mods")));
}

TEST_F(CreatedJobRequestTest, ENGINE010_S06_ADeclaredJobWinsWithoutRunningAnyCreatingJob) {
    std::string ws0 = workspaceText;
    ws0.replace(ws0.find("workspace {\n"), 12, "workspace {\n  rules          = \"rules\"\n");
    write("jolt.workspace", ws0);
    write("rules/gen.rules", R"(host sh
host mkdir

rule gen {
  use host.sh
  use host.mkdir
  job {
    outputs = ["gen/version.h"]
    run     = ["${host.sh}", "-c", "${host.mkdir} -p ${out}/gen && echo '#define VERSION 1' > ${out}/gen/version.h"]
  }
}
)");
    write("mods/jolt.build", R"(task mods {
  use rule.cxx.library
  use rule.gen
  cxx.modules = true
  cxx.sources = ["src/a.cppm", "src/b.cppm", "src/c.cppm"]
}
)");
    auto r = run({"mods:gen/version.h"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 1u) << printed;
    EXPECT_NE(printed.find("succeeded " + mods + " "), std::string::npos) << printed;
    EXPECT_NE(printed.find("gen/version.h"), std::string::npos) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.scan").empty()) << printed;
}

TEST_F(CreatedJobRequestTest, ENGINE010_S07_AnOutputThatNeitherADeclaredNorACreatedJobHas) {
    auto r = run({"mods:src/nosuch.cppm.o"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(ranJobs(r, "cxx.scan").size(), 3u) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.compile").empty()) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"" + mods + "\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"src/nosuch.cppm.o\""), std::string::npos) << e;
    ASSERT_EQ(r.errors.size(), 1u) << e;
    // The scans published their artifacts: again, no job runs and the
    // error is the same (rule 8).
    auto again = run({"mods:src/nosuch.cppm.o"});
    EXPECT_EQ(again.exit_code, 1) << printed;
    EXPECT_EQ(executed(again), 0u) << printed;
    EXPECT_EQ(again.errors, r.errors);
}

TEST_F(CreatedJobRequestTest, ENGINE010_S08_AFailingCreatingJobFailsTheBuild) {
    // An #if without its #endif: the scan's preprocessing fails.
    write("mods/src/c.cppm", "export module c;\n#if 1\nexport int c() { return 3; }\n");
    auto r = run({"mods:src/a.cppm.o"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find(mods + " cxx.scan src/c.cppm"), std::string::npos) << e << printed;
    EXPECT_EQ(e.find("src/a.cppm.o"), std::string::npos) << e;
    EXPECT_EQ(e.find("output"), std::string::npos) << e;
}

TEST_F(CreatedJobRequestTest, ENGINE010_S09_ACachedCreatedJobSaysSo) {
    ASSERT_EQ(run({"mods:src/a.cppm.o"}).exit_code, 0) << printed;
    auto r = run({"mods:src/a.cppm.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 0u) << printed;
    EXPECT_NE(printed.find("found in the cache: " + mods + " cxx.compile src/a.cppm.o"), std::string::npos) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/mods")));
}

// A pattern names the jobs that the creating jobs create too, once they all
// have run (ENGINE-014 rules 3 and 5).
TEST_F(CreatedJobRequestTest, ENGINE014_S06_CreatedJobsAreMatchedAfterTheCreatingJobsRan) {
    write("mods/jolt.build", "task mods {\n  use rule.cxx.library\n  cxx.modules = true\n  cxx.sources = [\"src/a.cppm\", \"src/b.cppm\"]\n}\n");
    auto r = run({"mods:src/*.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto scans = ranJobs(r, "cxx.scan");
    ASSERT_EQ(scans.size(), 2u) << printed;
    const JobInfo* a = ran(r, mods + " cxx.compile src/a.cppm.o");
    const JobInfo* b = ran(r, mods + " cxx.compile src/b.cppm.o");
    ASSERT_TRUE(a && b) << printed;
    for (const auto* s : scans) {
        EXPECT_LT(s->finished, a->started) << s->name;
        EXPECT_LT(s->finished, b->started) << s->name;
    }
    EXPECT_EQ(ranJobs(r, "cxx.compile").size(), 2u) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.archive").empty()) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/mods")));
    // Each hits the cache, each says so (rule 6).
    auto again = run({"mods:src/*.o"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(executed(again), 0u) << printed;
    EXPECT_NE(printed.find("found in the cache: " + mods + " cxx.compile src/a.cppm.o"), std::string::npos) << printed;
    EXPECT_NE(printed.find("found in the cache: " + mods + " cxx.compile src/b.cppm.o"), std::string::npos) << printed;
}

// Unlike an output, a pattern that a declared job matches needs the creating
// jobs too, so that it names the same jobs whatever the cache holds
// (ENGINE-014 rule 3).
TEST_F(CreatedJobRequestTest, ENGINE014_APatternADeclaredJobMatchesStillNeedsEveryCreatingJob) {
    std::string ws0 = workspaceText;
    ws0.replace(ws0.find("workspace {\n"), 12, "workspace {\n  rules          = \"rules\"\n");
    write("jolt.workspace", ws0);
    write("rules/gen.rules", R"(host sh
host mkdir

rule gen {
  use host.sh
  use host.mkdir
  job {
    outputs = ["src/version.o"]
    run     = ["${host.sh}", "-c", "${host.mkdir} -p ${out}/src && echo v > ${out}/src/version.o"]
  }
}
)");
    write("mods/jolt.build", R"(task mods {
  use rule.cxx.library
  use rule.gen
  cxx.modules = true
  cxx.sources = ["src/a.cppm", "src/b.cppm", "src/c.cppm"]
}
)");
    auto r = run({"mods:src/*.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranJobs(r, "cxx.scan").size(), 3u) << printed;
    EXPECT_EQ(ranJobs(r, "cxx.compile").size(), 3u) << printed;
    EXPECT_NE(printed.find("src/version.o"), std::string::npos) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.archive").empty()) << printed;
}

// A pattern that matches neither a declared nor a created job's output fails
// once the creating jobs have succeeded, naming the pattern and the task
// instance (ENGINE-014 rule 5).
TEST_F(CreatedJobRequestTest, ENGINE014_APatternNoCreatedJobMatchesFailsAfterTheCreatingJobs) {
    auto r = run({"mods:src/net/*"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(ranJobs(r, "cxx.scan").size(), 3u) << printed;
    EXPECT_TRUE(ranJobs(r, "cxx.compile").empty()) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"" + mods + "\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"src/net/*\""), std::string::npos) << e;
    ASSERT_EQ(r.errors.size(), 1u) << e;
}

// Shell completion offers the output of a job created from a creating job's
// artifact in the local cache, as jolt inspect -v shows it and jolt build
// accepts it (CLI-001 rule 9, ENGINE-010 rule 2): not before the scans have
// run, once they have.
TEST_F(CreatedJobRequestTest, CLI001_ACreatedJobsOutputIsOfferedOnceItsCreatingJobIsCached) {
    const std::string defaultCache = Join(base, "jolt");  // $XDG_CACHE_HOME/jolt
    auto complete = [&](const std::string& word) {
        auto [saved, had] = gopp::os::LookupEnv("XDG_CACHE_HOME");
        gopp::os::Setenv("XDG_CACHE_HOME", base);
        gopp::bytes::Buffer out, err;
        jolt::cli::Main({"__complete", "build", word}, ws, out, err);
        if (had) gopp::os::Setenv("XDG_CACHE_HOME", saved);
        else gopp::os::Unsetenv("XDG_CACHE_HOME");
        std::vector<std::string> candidates;
        std::istringstream in(out.String().str());
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with(":")) continue;
            candidates.push_back(line.substr(0, line.find('\t')));
        }
        return candidates;
    };
    const std::string word = mods + ":src/";
    const std::string created = mods + ":src/a.cppm.o";
    auto before = complete(word);
    EXPECT_EQ(std::find(before.begin(), before.end(), created), before.end());
    // Something is offered: the outputs of the jobs mods declares.
    EXPECT_FALSE(before.empty());
    ASSERT_EQ(runIn(ws, defaultCache, {"mods:src/b.cppm.o"}).exit_code, 0) << printed;
    auto after = complete(word);
    EXPECT_NE(std::find(after.begin(), after.end(), created), after.end());
    EXPECT_NE(std::find(after.begin(), after.end(), mods + ":src/c.cppm.o"), after.end());
}
