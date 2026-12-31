// End-to-end tests of a configuration whose jobs run inside an image,
// root = task <image> (SANDBOX-008): the image is built with rule.oci.build
// from a small static program the test builds first, which plays python3,
// gcc, g++, ar, go, rustc and cargo inside it, so that no registry or
// network is needed.
#include "acceptance/image_program.hpp"
#include "cache/local.hpp"
#include "cli/clean.hpp"
#include "engine/cpus.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/rust.hpp"
#include "oci/layout.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/bytes.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config py-env {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc13"
  root      = task py.env
}
)";

const char* rulesText = R"(host python3

toolchain gcc13 : gcc { version = "13" }

# Runs the image's python3 against the program of its dependency.
rule py.test {
  param probe: string
  use host.python3

  job {
    inputs  = deps.bin.program
    outputs = ["report.txt"]
    run     = ["${host.python3}", "-m", "pytest"] + deps.bin.program + ["${out}/report.txt", probe]
  }
  export report { files = outputs(".txt") }
}
)";

const char* imageDockerfile = R"(FROM scratch
COPY --chmod=755 fake /usr/bin/python3
ENV PATH=/usr/bin IMAGE_VAR=one
)";

class RootTest : public WorkspaceTest {
protected:
    // Serves downloads (DOWNLOAD-001), if a test starts it.
    gopp::ptr<gopp::httptest::Server> server;
    static std::string fake;  // the image's program, built once

    static void SetUpTestSuite() {
#if !defined(__linux__)
        return;  // an image's program, and so the image, is Linux's
#endif
        if (jolt::sandbox::Unavailable() || !OnPath("g++")) return;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "root-fake-" + std::to_string(gopp::os::Getpid()));
        RemoveAll(dir);
        WriteFile(Join(dir, "ws/jolt.workspace"), R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        WriteFile(Join(dir, "ws/fake/jolt.build"), "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
        WriteFile(Join(dir, "ws/fake/fake.c"), ImageProgramSource);
        SessionOptions o;
        o.cwd = Join(dir, "ws");
        o.requests = {"fake"};
        o.cache_dir = Join(dir, "cache");
        std::string out;
        o.print = [&](const std::string& s) { out += s; };
        auto r = RunSession(o);
        const std::string program = Join(dir, "ws/.jolt/out/linux-amd64-gcc/fake/bin/fake");
        if (r.exit_code != 0 || !IsRegular(program)) {
            for (const auto& e : r.errors) out += e + "\n";
            ADD_FAILURE() << "the image's program can't be built:\n" << out;
            return;
        }
        fake = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "root-fake-" + std::to_string(gopp::os::Getpid()) + ".bin");
        CopyFile(program, fake);
        RemoveAll(dir);
    }
    static void TearDownTestSuite() {
        if (!fake.empty()) Remove(fake);
        fake.clear();
    }

    void SetUp() override {
        JOLT_SKIP_LINUX_WORKSPACE();
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ to build the image's program with";
        ASSERT_FALSE(fake.empty()) << "the image's program wasn't built";
        makeWorkspace("root-");
        write("jolt.workspace", workspaceText);
        write("rules/py.rules", rulesText);
        // The image: the program as python3, from scratch.
        write("image/jolt.build", "task py.env {\n  use rule.oci.build\n}\n");
        write("image/Dockerfile", imageDockerfile);
        CopyFile(fake, Join(ws, "image/fake"));
        // The program the tests run, built outside the image (static, so
        // that the image's python3 can run it).
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"app.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
        write("app/app.c", "#include <stdio.h>\nint main(void) { puts(\"app ran\"); return 0; }\n");
        write("tests/jolt.build", std::format(R"(task test {{
  use config.py-env
  requires = [app@linux-amd64-gcc]
  use rule.py.test {{ probe = "{}" }}
}}
)",
                                              Join(base, "secret.txt")));
        WriteFile(Join(base, "secret.txt"), "the machine's\n");
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    SessionResult run(const std::vector<std::string>& requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = requests;
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        if (server) o.http.transport = server->Client().Transport;
        return RunSession(o);
    }
    // The names of the jobs that executed, of instances whose names start
    // with prefix.
    static std::vector<std::string> executed(const SessionResult& r, const std::string& prefix) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(prefix)) out.push_back(j.name);
        }
        return out;
    }
    std::string report() const {
        const std::string p = Join(ws, ".jolt/out/py-env/test/report/report.txt");
        return IsRegular(p) ? ReadFile(p) : "(no " + p + ")";
    }
    // The digest of the image py.env, as its artifact holds it.
    std::string imageDigest() {
        for (const auto& rel : WalkTree(Join(cache, "artifacts"))) {
            if (rel.ends_with("/py.env.digest")) {
                std::string d = ReadFile(Join(cache, "artifacts", rel));
                while (!d.empty() && d.back() == '\n') d.pop_back();
                return d;
            }
        }
        return "(none)";
    }
    // The influences of the jobs of a request, as jolt inspect computes them.
    std::vector<Inspection::Job> inspectJobs(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, request, InspectLevel::debug);
        if (!r.inspection) {
            std::string e;
            for (const auto& x : r.errors) e += x + "\n";
            ADD_FAILURE() << e;
            return {};
        }
        return r.inspection->jobs;
    }
    // The image digest the first job of a request's fingerprint covers.
    std::string rootOf(const std::string& request) {
        auto jobs = inspectJobs(request);
        if (jobs.empty() || !jobs.front().influences) return "(none)";
        return jobs.front().influences->root;
    }
};

std::string RootTest::fake;

}  // namespace

TEST_F(RootTest, SANDBOX008_S01_AJobOfTheConfigurationRunsInsideTheImage) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string rep = report();
    // The image's python3, found on the image's PATH, with the program of
    // app at its usual path below the job's deps.
    EXPECT_NE(rep.find("run: /usr/bin/python3 -m pytest "), std::string::npos) << rep;
    EXPECT_NE(rep.find("/linux-amd64-gcc/app/bin/app\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("program: app ran\n"), std::string::npos) << rep;
    // The image as /, read-only; nothing else of the machine.
    EXPECT_NE(rep.find("root: read-only\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("host: missing\n"), std::string::npos) << rep;
    // Its environment starts from the image's ENV.
    EXPECT_NE(rep.find("IMAGE_VAR: one\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("PATH: /usr/bin\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("USER: jolt\n"), std::string::npos) << rep;
    // Unpacked once into the local cache, by the image's digest; a second
    // build uses it as it is.
    const std::string digest = imageDigest();
    ASSERT_TRUE(digest.starts_with("sha256:")) << digest;
    const std::string root = Join(cache, "roots", digest.substr(7));
    EXPECT_TRUE(IsRegular(Join(root, "rootfs/usr/bin/python3")));
    EXPECT_EQ(ReadDirNames(Join(cache, "roots")).size(), 1u);
    const long long unpacked = ModTime(Join(root, "config.json"));
    // The job again, with another probe, in the same image.
    std::string text = ReadFile(Join(ws, "tests/jolt.build"));
    text.replace(text.find("secret.txt"), 10, "other.txt");
    write("tests/jolt.build", text);
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "test@py-env ").size(), 1u) << printed;
    EXPECT_EQ(ModTime(Join(root, "config.json")), unpacked);
    EXPECT_EQ(ReadDirNames(Join(cache, "roots")).size(), 1u);
}

TEST_F(RootTest, DSL046_AHostProgramAtAPathIsTheImages) {
    // Outside the image's PATH.
    const std::string python = "host python3\n";
    std::string rules = rulesText;
    ASSERT_TRUE(rules.starts_with(python));
    write("rules/py.rules", "host python3 { path = \"/opt/py/python3\" }\n" + rules.substr(python.size()));
    std::string file = imageDockerfile;
    file.replace(file.find("/usr/bin/python3"), std::string_view("/usr/bin/python3").size(), "/opt/py/python3");
    write("image/Dockerfile", file);
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("run: /opt/py/python3 -m pytest "), std::string::npos) << report();
    // An image without it.
    write("image/Dockerfile", imageDockerfile);
    r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the host program python3 isn't at its path /opt/py/python3 in the image "), std::string::npos) << errors(r);
}

TEST_F(RootTest, SANDBOX008_S02_AProgramBuiltInAnotherConfigurationIsUsedFromTheImage) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_TRUE(instance(r, "app@linux-amd64-gcc")) << printed;
    EXPECT_TRUE(instance(r, "test@py-env"));
    EXPECT_FALSE(instance(r, "app@py-env"));
    EXPECT_FALSE(executed(r, "app@linux-amd64-gcc ").empty());
    EXPECT_NE(report().find("program: app ran\n"), std::string::npos) << report();
    // app's jobs ran outside the image, with the machine's toolchain: their
    // fingerprints cover no image; test's job covers the image's digest.
    for (const auto& j : inspectJobs("app")) {
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, "") << j.name;
    }
    auto jobs = inspectJobs("test");
    ASSERT_EQ(jobs.size(), 1u);
    ASSERT_TRUE(jobs[0].influences);
    EXPECT_EQ(jobs[0].influences->root, imageDigest());
}

TEST_F(RootTest, SANDBOX008_S03_TheImagesDigestIdentifiesTheEnvironment) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string first = rootOf("test");
    const auto before = instance(r, "test@py-env")->fingerprints;
    // Another image: test's job runs again, app's are found in the cache.
    write("image/Dockerfile", std::string(imageDockerfile) + "ENV IMAGE_VAR=two\n");
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(instance(r, "test@py-env")->fingerprints, before);
    EXPECT_EQ(executed(r, "test@py-env ").size(), 1u);
    EXPECT_TRUE(executed(r, "app@linux-amd64-gcc ").empty()) << printed;
    EXPECT_NE(report().find("IMAGE_VAR: two\n"), std::string::npos) << report();
    EXPECT_NE(rootOf("test"), first);
    EXPECT_EQ(ReadDirNames(Join(cache, "roots")).size(), 2u);
    // The same image gives the same fingerprint again.
    write("image/Dockerfile", imageDockerfile);
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(instance(r, "test@py-env")->fingerprints, before);
    EXPECT_TRUE(executed(r, "test@py-env ").empty()) << printed;
}

TEST_F(RootTest, SANDBOX008_S04_TheConfigurationsToolchainIsFoundInsideTheImage) {
    write("image/Dockerfile", std::string(imageDockerfile) +
                                  "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n");
    write("ext/jolt.build", "task ext {\n  use rule.cxx.executable\n  cxx.sources = [\"ext.c\"]\n}\n");
    write("ext/ext.c", "int main(void) { return 0; }\n");
    auto r = run({"ext@py-env"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The compile and the link ran the image's drivers.
    const std::string program = Join(ws, ".jolt/out/py-env/ext/bin/ext");
    ASSERT_TRUE(IsRegular(program)) << printed;
    EXPECT_TRUE(ReadFile(program).starts_with("built by /usr/bin/gcc 13.2.0 from ")) << ReadFile(program);
    bool compiled = false;
    for (const auto& j : inspectJobs("ext@py-env")) {
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        // The toolchain's identity: the image's digest with its drivers'
        // paths and version, not their contents.
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("root-toolchain");
        e.String(imageDigest());
        e.String("gcc");
        e.String("/usr/bin/g++");
        e.String("/usr/bin/gcc");
        e.String("/usr/bin/ar");
        e.String("13.2.0");
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(h.Final())) << j.name;
        compiled = compiled || j.kind == "cxx.compile";
    }
    EXPECT_TRUE(compiled);
}

TEST_F(RootTest, SANDBOX008_S05_ARootTaskWithoutAnImageIsAnError) {
    std::string text = workspaceText;
    text.replace(text.find("root      = task py.env"), 23, "root      = task app");
    write("jolt.workspace", text);
    auto r = run({"test"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the configuration \"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"app\" publishes no image"), std::string::npos) << e;
}

TEST_F(RootTest, SANDBOX008_S06_AnImageForAnotherPlatformIsAnError) {
    write("image/jolt.build", "task py.env {\n  use rule.oci.build\n  oci.platform = \"linux/arm64\"\n}\n");
    auto r = run({"test"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the configuration \"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("linux/arm64"), std::string::npos) << e;
    EXPECT_NE(e.find("linux/amd64"), std::string::npos) << e;
}

// Rule 1: a configuration's root task is built outside it; a task that
// pins it into the configuration itself is an error naming it.
TEST_F(RootTest, SANDBOX008_ARootTaskPinnedToItsOwnConfigurationIsAnError) {
    write("image/jolt.build", "task py.env {\n  use config.py-env\n  use rule.oci.build\n}\n");
    auto r = run({"test"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("py-env"), std::string::npos) << e;
    EXPECT_NE(e.find("py.env"), std::string::npos) << e;
}

// The unpacked root is local cache content as artifacts are (CACHE-001,
// ENGINE-012): it counts toward the size limit, is evicted when the cache is
// over it and no job uses it, and is unpacked again by the next job that
// needs it; jolt clean removes it.
TEST_F(RootTest, SANDBOX008_TheUnpackedRootIsLocalCacheContent) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string root = Join(cache, "roots", imageDigest().substr(7));
    const std::string python3 = Join(root, "rootfs/usr/bin/python3");
    ASSERT_TRUE(IsRegular(python3));
    {
        auto opened = jolt::cache::LocalCache::Open(cache);
        auto& lc = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
        // Counted: the artifacts alone are less than the whole by the root.
        std::uint64_t artifacts = 0;
        for (const auto& rel : WalkTree(Join(cache, "artifacts"))) {
            if (IsRegular(Join(cache, "artifacts", rel))) artifacts += ReadFile(Join(cache, "artifacts", rel)).size();
        }
        EXPECT_GE(lc.Size(), artifacts + ReadFile(python3).size());
    }
    {
        // Over a limit of one byte, with no job running: evicted.
        auto opened = jolt::cache::LocalCache::Open(cache, 1);
        std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened)->EvictToLimit();
        EXPECT_FALSE(Exists(root));
    }
    // The next job that needs it unpacks it again.
    std::string text = ReadFile(Join(ws, "tests/jolt.build"));
    text.replace(text.find("secret.txt"), 10, "other.txt");
    write("tests/jolt.build", text);
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("root: read-only\n"), std::string::npos) << report();
    EXPECT_TRUE(IsRegular(python3));
    // jolt clean --yes removes it with the artifacts.
    jolt::cli::CleanOptions o;
    o.yes = true;
    o.cache_dir = cache;
    gopp::bytes::Buffer out, err;
    ASSERT_EQ(jolt::cli::Clean(o, ws, out, err), 0) << out.String().str() << err.String().str();
    EXPECT_FALSE(Exists(root));
    EXPECT_TRUE(ReadDirNames(Join(cache, "roots")).empty());
    EXPECT_TRUE(ReadDirNames(Join(cache, "tmp")).empty());
}

namespace {

// The identity of a file inside an image: its digest and path (SANDBOX-008).
std::string rootFile(const std::string& digest, const std::string& path) {
    jolt::ident::Hasher h;
    jolt::ident::Encoder e(h);
    e.Field("root-file");
    e.String(digest);
    e.String(path);
    return jolt::ident::Hex(h.Final());
}

// The identity of the image's C/C++ toolchain (SANDBOX-008 S04).
jolt::ident::Digest rootCxx(const std::string& digest, const std::string& cxx, const std::string& cc) {
    jolt::ident::Hasher h;
    jolt::ident::Encoder e(h);
    e.Field("root-toolchain");
    e.String(digest);
    e.String("gcc");
    e.String(cxx);
    e.String(cc);
    e.String("/usr/bin/ar");
    e.String("13.2.0");
    return h.Final();
}

// A job's host identity by name, as hex; "(none)" if it has none.
std::string hostOf(const Inspection::Job& j, const std::string& name) {
    for (const auto& [n, d] : j.influences->hosts) {
        if (n == name) return jolt::ident::Hex(d);
    }
    return "(none)";
}

// What a compile's fingerprint covers of a pkg-config module: its name,
// version and cflags (PKGCONFIG-002).
std::string moduleCflags(const std::string& module, const std::string& version, const std::vector<std::string>& cflags) {
    jolt::ident::Hasher h;
    jolt::ident::Encoder e(h);
    e.Field("pkgconfig-cflags");
    e.String(module);
    e.String(version);
    e.List(cflags.size());
    for (const auto& f : cflags) e.String(f);
    return jolt::ident::Hex(h.Final());
}

}  // namespace

// Rule 3 for a go toolchain (DSL-023, GO-001): go is found on the image's
// PATH and asked inside the image for its GOROOT and version; it is
// identified by the image's digest with its path, GOROOT and version,
// without hashing GOROOT, and the go.build job runs it inside the image.
TEST_F(RootTest, SANDBOX008_AGoToolchainIsFoundInsideTheImage) {
    write("jolt.workspace", std::string(workspaceText) +
                                "config img-go {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"go122\"]\n  root      = task py.env\n}\n");
    write("rules/go.rules", "toolchain go122 : go { version = \"1.22\" }\n");
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/go\n");
    write("svc/jolt.build", "task svc {\n  use config.img-go\n  use rule.go.executable\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/main.go", "package main\n\nfunc main() {}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The image's go built it, for the configuration's platform.
    const std::string program = Join(ws, ".jolt/out/img-go/svc/bin/svc");
    ASSERT_TRUE(IsRegular(program)) << printed;
    EXPECT_EQ(ReadFile(program), "built by /usr/bin/go 1.22.5 for linux/amd64\n");
    bool built = false;
    for (const auto& j : inspectJobs("svc")) {
        if (j.kind != "go.build") continue;
        built = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("root-go-toolchain");
        e.String(imageDigest());
        e.String("/usr/bin/go");
        e.String("/usr/lib/go");
        e.String("1.22.5");
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(h.Final())) << j.name;
    }
    EXPECT_TRUE(built);
    // A definition of another version than the image's go is an error
    // naming both.
    write("rules/go.rules", "toolchain go122 : go { version = \"1.23\" }\n");
    r = run({"svc"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("of version 1.23"), std::string::npos) << e;
    EXPECT_NE(e.find("/usr/bin/go of version 1.22.5"), std::string::npos) << e;
}

// ZIG-001 rule 12, S15: in a configuration with an image root, zig is
// found on the image's PATH and asked inside the image for its version; it
// is identified by the image's digest and its path there, not its files;
// the zig.build job runs it inside the image. A definition of another
// version, or an image without zig, is an error naming zig, the image and
// the configuration.
TEST_F(RootTest, ZIG001_S15_InAConfigurationWithAnImageRootTheImagesZigBuildsTheProgram) {
    write("jolt.workspace", std::string(workspaceText) +
                                "config linux-amd64-img {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"zig\"]\n  root      = task py.env\n}\n");
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/zig\n");
    write("hello/jolt.build", "task hello {\n  use rule.zig.executable\n}\n");
    write("hello/main.zig", "pub fn main() void {}\n");
    auto r = run({"hello@linux-amd64-img"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The image's zig built it inside the image, for the configuration's
    // target, with its caches in the job's temp directory.
    const std::string program = Join(ws, ".jolt/out/linux-amd64-img/hello/bin/main");
    ASSERT_TRUE(IsRegular(program)) << printed;
    const std::string text = ReadFile(program);
    EXPECT_TRUE(text.starts_with("built by /usr/bin/zig 0.14.1 for x86_64-linux, global cache /")) << text;
    EXPECT_TRUE(text.ends_with("/zig-global-cache\n")) << text;
    bool built = false;
    for (const auto& j : inspectJobs("hello@linux-amd64-img")) {
        if (j.kind != "zig.build") continue;
        built = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("root-zig-toolchain");
        e.String(imageDigest());
        e.String("/usr/bin/zig");
        e.String("0.14.1");
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(h.Final())) << j.name;
    }
    EXPECT_TRUE(built);
    // A definition of another version than the image's zig.
    write("rules/zig.rules", "toolchain zig013 : zig { version = \"0.13\" }\n");
    write("jolt.workspace", std::string(workspaceText) +
                                "config linux-amd64-img {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"zig013\"]\n  root      = task py.env\n}\n");
    r = run({"hello@linux-amd64-img"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("of version 0.13"), std::string::npos) << e;
    EXPECT_NE(e.find("/usr/bin/zig of version 0.14.1"), std::string::npos) << e;
    // An image without zig fails the job, naming zig, the image and the
    // configuration.
    write("rules/zig.rules", "toolchain zig013 : zig { version = \"0.14\" }\n");
    write("image/Dockerfile", imageDockerfile);
    r = run({"hello@linux-amd64-img"});
    ASSERT_NE(r.exit_code, 0) << printed;
    e = errors(r);
    for (const char* s : {"zig", "the image sha256:", "of the configuration \"linux-amd64-img\"", "no zig on its PATH", "hello@linux-amd64-img"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// Rule 3 for a rust toolchain (DSL-023, RUST-001): rustc and cargo are found
// on the image's PATH, rustc asked inside the image for its version, host
// and sysroot, whose target's standard library must be in the image; it is
// identified by the image's digest with their paths, the sysroot, version
// and host, without hashing the sysroot. The rust.build job runs cargo
// inside the image, and links with the image's C/C++ toolchain.
TEST_F(RootTest, SANDBOX008_ARustToolchainIsFoundInsideTheImage) {
    write("jolt.workspace", std::string(workspaceText) + "config img-rust {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", "
                                                         "\"rust\"]\n  root      = task py.env\n}\n");
    const std::string tools = "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n"
                              "COPY --chmod=755 fake /usr/bin/rustc\nCOPY --chmod=755 fake /usr/bin/cargo\n";
    write("image/Dockerfile", std::string(imageDockerfile) + tools);
    write("tool/jolt.build", "task tool {\n  use config.img-rust\n  use rule.rust.executable\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn main() {}\n");
    // Without the target's standard library in the image: an error naming it.
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("has no standard library for the target x86_64-unknown-linux-gnu"), std::string::npos) << errors(r);
    write("image/marker", "\n");
    write("image/Dockerfile", std::string(imageDockerfile) + tools + "COPY marker /usr/lib/rustlib/x86_64-unknown-linux-gnu/lib/marker\n");
    RemoveAll(cache);  // so that imageDigest() finds this image only
    r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string program = Join(ws, ".jolt/out/img-rust/tool/bin/tool");
    ASSERT_TRUE(IsRegular(program)) << printed;
    EXPECT_EQ(ReadFile(program), "built by /usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by /usr/bin/gcc\n");
    bool built = false;
    for (const auto& j : inspectJobs("tool")) {
        if (j.kind != "rust.build") continue;
        built = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("root-rust-toolchain");
        e.String(imageDigest());
        e.String("/usr/bin/rustc");
        e.String("/usr/bin/cargo");
        e.String("/usr");
        e.String("1.80.0");
        e.String("x86_64-unknown-linux-gnu");
        jolt::ident::Hasher both;
        jolt::ident::Encoder be(both);
        be.Field("rust-cxx-toolchains");
        be.Bytes(jolt::ident::RustTargetIdentity(h.Final(), "x86_64-unknown-linux-gnu"));
        be.Bytes(rootCxx(imageDigest(), "/usr/bin/g++", "/usr/bin/gcc"));
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(both.Final())) << j.name;
    }
    EXPECT_TRUE(built);
}

// Rule 3 for system libraries described by a pkg-config module
// (PKGCONFIG-002): Jolt's pkg-config finds the module in the image's
// PKG_CONFIG_PATH and the image's toolchain's directories, reading the
// image's .pc files, with paths inside the image; the include directories
// it names and the libraries its -l name are identified by the image's
// digest and their paths.
TEST_F(RootTest, SANDBOX008_APkgConfigSyslibIsFoundInsideTheImage) {
    write("rules/system.rules", "syslib z {\n  pkgconfig = \"zlib\"\n}\nsyslib y {\n  pkgconfig = \"yy\"\n}\n");
    write("image/zlib.pc", "prefix=/usr\nincludedir=${prefix}/include/zlib-img\nName: zlib\nVersion: 1.3\nLibs: -L${prefix}/lib -lz\n"
                           "Cflags: -I${includedir} -DZ_IMG\n");
    write("image/yy.pc", "Name: yy\nVersion: 2\nLibs: -lyy\nCflags: -I/opt/yy/include\n");
    write("image/zlib.h", "\n");
    write("image/libz.a", "!<arch>\n");
    write("image/libyy.a", "!<arch>\n");
    write("image/Dockerfile", std::string(imageDockerfile) +
                                  "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n"
                                  "COPY zlib.pc /usr/lib/pkgconfig/zlib.pc\nCOPY zlib.h /usr/include/zlib-img/zlib.h\nCOPY libz.a /usr/lib/libz.a\n"
                                  "COPY yy.pc /opt/pc/yy.pc\nCOPY zlib.h /opt/yy/include/yy.h\nCOPY libyy.a /usr/lib/libyy.a\nENV PKG_CONFIG_PATH=/opt/pc\n");
    write("ext/jolt.build", "task ext {\n  use rule.cxx.executable\n  requires    = [syslib.z, syslib.y]\n  cxx.sources = [\"ext.c\"]\n}\n");
    write("ext/ext.c", "int main(void) { return 0; }\n");
    auto r = run({"ext@py-env"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string digest = imageDigest();
    bool compiled = false, linked = false;
    for (const auto& j : inspectJobs("ext@py-env")) {
        ASSERT_TRUE(j.influences) << j.name;
        if (j.kind == "cxx.compile") {
            compiled = true;
            // The modules' cflags, with paths inside the image.
            EXPECT_EQ(hostOf(j, "syslib.z pkgconfig zlib"), moduleCflags("zlib", "1.3", {"-I/usr/include/zlib-img", "-DZ_IMG"}));
            EXPECT_EQ(hostOf(j, "syslib.y pkgconfig yy"), moduleCflags("yy", "2", {"-I/opt/yy/include"}));
            EXPECT_EQ(hostOf(j, "syslib.z include /usr/include/zlib-img"), rootFile(digest, "/usr/include/zlib-img"));
            EXPECT_EQ(hostOf(j, "syslib.y include /opt/yy/include"), rootFile(digest, "/opt/yy/include"));
        }
        if (j.kind == "cxx.link") {
            linked = true;
            EXPECT_EQ(hostOf(j, "syslib.z/z"), rootFile(digest, "/usr/lib/libz.a"));
            EXPECT_EQ(hostOf(j, "syslib.y/yy"), rootFile(digest, "/usr/lib/libyy.a"));
        }
    }
    EXPECT_TRUE(compiled);
    EXPECT_TRUE(linked);
    // A module the image doesn't have names the image.
    write("rules/system.rules", "syslib z {\n  pkgconfig = \"zlib-none\"\n}\nsyslib y {\n  pkgconfig = \"yy\"\n}\n");
    r = run({"ext@py-env"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("needs the pkg-config module \"zlib-none\", which isn't in the image " + digest), std::string::npos) << errors(r);
}

// A Python job (DSL-025) in a configuration with a root runs the image's
// python3, found on the image's PATH, with the image's environment, and is
// identified by the image's digest and that path.
TEST_F(RootTest, SANDBOX008_APythonJobRunsTheImagesPython3) {
    write("rules/pyjob.rules", "rule py.job {\n  job {\n    outputs = [\"report.txt\"]\n    run     = python { (out / \"report.txt\").write_text(\"hi\") }\n"
                               "  }\n  export report { files = outputs(\".txt\") }\n}\n");
    write("pyjob/jolt.build", "task pyjob {\n  use config.py-env\n  use rule.py.job\n}\n");
    auto r = run({"pyjob"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string p = Join(ws, ".jolt/out/py-env/pyjob/report/report.txt");
    ASSERT_TRUE(IsRegular(p)) << printed;
    const std::string rep = ReadFile(p);
    EXPECT_NE(rep.find("python job: /usr/bin/python3 -I -S -B\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("IMAGE_VAR: one\n"), std::string::npos) << rep;
    EXPECT_NE(rep.find("PATH: /usr/bin\n"), std::string::npos) << rep;
    auto jobs = inspectJobs("pyjob");
    ASSERT_EQ(jobs.size(), 1u);
    ASSERT_TRUE(jobs[0].influences);
    EXPECT_EQ(jobs[0].influences->root, imageDigest());
    EXPECT_EQ(hostOf(jobs[0], "python3"), rootFile(imageDigest(), "/usr/bin/python3"));
}

namespace {

// The identity of the image's go (SANDBOX-008 rule 3, GO-001).
jolt::ident::Digest rootGo(const std::string& digest) {
    jolt::ident::Hasher h;
    jolt::ident::Encoder e(h);
    e.Field("root-go-toolchain");
    e.String(digest);
    e.String("/usr/bin/go");
    e.String("/usr/lib/go");
    e.String("1.22.5");
    return h.Final();
}

// The identity of the image's rust for x86_64-unknown-linux-gnu, which
// links with the image's C/C++ toolchain (SANDBOX-008 rule 3, RUST-001).
std::string rootRustWithCxx(const std::string& digest) {
    jolt::ident::Hasher h;
    jolt::ident::Encoder e(h);
    e.Field("root-rust-toolchain");
    e.String(digest);
    e.String("/usr/bin/rustc");
    e.String("/usr/bin/cargo");
    e.String("/usr");
    e.String("1.80.0");
    e.String("x86_64-unknown-linux-gnu");
    jolt::ident::Hasher both;
    jolt::ident::Encoder be(both);
    be.Field("rust-cxx-toolchains");
    be.Bytes(jolt::ident::RustTargetIdentity(h.Final(), "x86_64-unknown-linux-gnu"));
    be.Bytes(rootCxx(digest, "/usr/bin/g++", "/usr/bin/gcc"));
    return jolt::ident::Hex(both.Final());
}

// Whether a job whose name contains part executed (its lookup missed).
bool ranJob(const SessionResult& r, const std::string& part) {
    return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "job" && j.name.find(part) != std::string::npos; });
}

const char* goConfig = "config img-go {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"go122\"]\n  root      = task py.env\n}\n";
const char* rustConfig = "config img-rust {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"rust\"]\n  root      = task py.env\n}\n";
const char* cxxTools = "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n";
const char* rustTools = "COPY --chmod=755 fake /usr/bin/rustc\nCOPY --chmod=755 fake /usr/bin/cargo\n"
                        "COPY marker /usr/lib/rustlib/x86_64-unknown-linux-gnu/lib/marker\n";

// Writes the module of GO-002 below ws, in the configuration img-go, whose
// image has go: the packages parse and store with their tests, tested by
// the task svc.test with rule.go.test.
void goModule(const std::string& ws) {
    auto write = [&](const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); };
    write("jolt.workspace", std::string(workspaceText) + goConfig);
    write("rules/go.rules", "toolchain go122 : go { version = \"1.22\" }\n");
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/go\n");
    write("svc/jolt.build", "task svc.test {\n  use config.img-go\n  param parallel: bool = false\n  use rule.go.test { parallel = parallel }\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/parse/parse.go", "package parse\n\nfunc Escape(s string) string { return s }\n");
    write("svc/parse/parse_test.go", "package parse\n\nimport \"testing\"\n\nfunc TestEscape(t *testing.T) {}\n\nfunc TestOther(t *testing.T) {}\n");
    write("svc/store/store.go", "package store\n\nfunc Put(k string) string { return k }\n");
    write("svc/store/store_test.go", "package store\n\nimport \"testing\"\n\nfunc TestPut(t *testing.T) {}\n");
}

// Writes the workspace of RUST-002 below ws, in the configuration img-rust,
// whose image has rustc, cargo and the C/C++ toolchain: the package tool,
// tested by the task tool.test with rule.rust.test.
void rustWorkspace(const std::string& ws) {
    auto write = [&](const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); };
    write("jolt.workspace", std::string(workspaceText) + rustConfig);
    write("image/marker", "\n");
    write("image/Dockerfile", std::string(imageDockerfile) + cxxTools + rustTools);
    write("tool/jolt.build", "task tool.test {\n  use config.img-rust\n  param parallel: bool = false\n  use rule.rust.test { parallel = parallel }\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn main() {}\n\n#[cfg(test)]\nmod tests {\n    #[test]\n    fn it_works() {}\n}\n");
}

// The report of a task instance's tests in a configuration.
std::string testReport(const std::string& ws, const std::string& config, const std::string& instance, const std::string& task) {
    const std::string p = Join(ws, ".jolt/out", config, instance, "report", task + ".xml");
    return IsRegular(p) ? ReadFile(p) : "(no " + p + ")";
}

}  // namespace

// Rule 3 for a go.test job (GO-002, parallel = false): it runs the image's
// go test for every package, whose JSON becomes its report, and writes its
// depfile from the image's go list -deps -test, so that a file no package
// reads doesn't test again and a test file does. Its fingerprint covers the
// image's digest and its go's identity.
TEST_F(RootTest, SANDBOX008_AGoTestJobRunsTheImagesGo) {
    goModule(ws);
    write("svc/README.md", "svc\n");
    auto r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "go.test ./...")) << printed;
    const std::string xml = testReport(ws, "img-go", "svc.test", "svc.test");
    for (const char* s : {"TestEscape", "TestOther", "TestPut", "example.com/svc/parse", "example.com/svc/store",
                          "/usr/bin/go for linux/amd64, CGO_ENABLED=0, CC=(unset)"}) {
        EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
    }
    bool tested = false;
    for (const auto& j : inspectJobs("svc.test")) {
        if (j.kind != "go.test") continue;
        tested = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(rootGo(imageDigest()))) << j.name;
    }
    EXPECT_TRUE(tested);
    // Its depfile names the packages' files that the image's go listed.
    write("svc/README.md", "svc, edited\n");
    r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "go.test")) << printed;
    write("svc/store/store_test.go", "package store\n\nimport \"testing\"\n\nfunc TestPut(t *testing.T) {}\n\nfunc TestGet(t *testing.T) {}\n");
    r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "go.test ./...")) << printed;
    EXPECT_NE(testReport(ws, "img-go", "svc.test", "svc.test").find("TestGet"), std::string::npos) << testReport(ws, "img-go", "svc.test", "svc.test");
}

// Rule 3 for a go.list job and the go.test jobs it creates (GO-002,
// parallel = true): the image's go lists the packages with tests and their
// files, and each package is tested by the image's go; every one of these
// jobs is identified by the image's digest and its go, and a package whose
// files are unchanged is found in the cache.
TEST_F(RootTest, SANDBOX008_AGoListJobAndTheTestJobsItCreatesRunTheImagesGo) {
    goModule(ws);
    auto r = run({"svc.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "go.list ./...")) << printed;
    EXPECT_TRUE(ranJob(r, "go.test example.com/svc/parse")) << printed;
    EXPECT_TRUE(ranJob(r, "go.test example.com/svc/store")) << printed;
    const std::string xml = testReport(ws, "img-go", "svc.test+parallel=true", "svc.test");
    for (const char* s : {"TestEscape", "TestOther", "TestPut", "/usr/bin/go for linux/amd64, CGO_ENABLED=0"}) {
        EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
    }
    // The go.list job, which jolt inspect shows (the jobs it creates aren't
    // declared jobs, ENGINE-009).
    int listed = 0;
    for (const auto& j : inspectJobs("svc.test:parallel=true")) {
        if (j.kind != "go.list") continue;
        ++listed;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest()) << j.name;
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(rootGo(imageDigest()))) << j.name;
    }
    EXPECT_EQ(listed, 1);
    // The files the image's go listed for store are its test job's inputs.
    write("svc/store/store.go", "package store\n\nfunc Put(k string) string { return k + \"\" }\n");
    r = run({"svc.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "go.test example.com/svc/parse")) << printed;
    EXPECT_TRUE(ranJob(r, "go.test example.com/svc/store")) << printed;
    // The created go.test jobs' fingerprints cover the image's digest too
    // (rule 4): another image lists and tests every package again.
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/go\nENV IMAGE_VAR=two\n");
    r = run({"svc.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "go.list ./...")) << printed;
    EXPECT_TRUE(ranJob(r, "go.test example.com/svc/parse")) << printed;
    EXPECT_TRUE(ranJob(r, "go.test example.com/svc/store")) << printed;
}

// Rule 3 for a go job with cgo (GO-001 rule 4): its C/C++ toolchain is the
// image's too, found inside it as for a compile, and the job runs the
// image's go with CC and CXX the image's drivers' paths; its identity
// combines the image's go and C/C++ toolchain. An image without the C/C++
// toolchain fails the job, naming the image.
TEST_F(RootTest, SANDBOX008_ACgoJobUsesTheImagesGoAndCToolchain) {
    goModule(ws);
    write("jolt.workspace", std::string(workspaceText) + goConfig +
                                "config img-cgo {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"go122\"]\n"
                                "  root      = task py.env\n}\n");
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/go\n" + cxxTools);
    write("cgo/jolt.build", "task cgo.app {\n  use config.img-cgo\n  use rule.go.executable\n  go.cgo = true\n}\n");
    write("cgo/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("cgo/go.sum", "");
    write("cgo/main.go", "package main\n\n// int answer(void) { return 42; }\nimport \"C\"\n\nfunc main() { println(C.answer()) }\n");
    auto r = run({"cgo.app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string program = Join(ws, ".jolt/out/img-cgo/cgo.app/bin/cgo");
    ASSERT_TRUE(IsRegular(program)) << printed;
    // The image's go, and the image's gcc as CC, which it ran inside the image.
    EXPECT_EQ(ReadFile(program), "built by /usr/bin/go 1.22.5 for linux/amd64 with cgo, CC=/usr/bin/gcc 13.2.0, CXX=/usr/bin/g++\n");
    const std::string digest = imageDigest();
    bool built = false;
    for (const auto& j : inspectJobs("cgo.app")) {
        if (j.kind != "go.build") continue;
        built = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, digest);
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("go-cgo-toolchains");
        e.Bytes(rootGo(digest));
        e.Bytes(rootCxx(digest, "/usr/bin/g++", "/usr/bin/gcc"));
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(h.Final())) << j.name;
    }
    EXPECT_TRUE(built);
    // Without the image's C/C++ toolchain: the job fails naming the image;
    // the machine's gcc isn't used.
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/go\n");
    RemoveAll(cache);  // so that imageDigest() finds this image only
    r = run({"cgo.app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the image " + imageDigest() + " of the configuration \"img-cgo\" has no "), std::string::npos) << e;
}

// Rule 3 for a rust.test job (RUST-002, parallel = false): it runs the
// image's cargo metadata and cargo test, which builds with the image's rustc
// and links with the image's C/C++ toolchain, and libtest's output becomes
// its report. Its fingerprint covers the image's digest and the identities
// of its rust and C/C++ toolchains.
TEST_F(RootTest, SANDBOX008_ARustTestJobRunsTheImagesCargo) {
    rustWorkspace(ws);
    auto r = run({"tool.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "rust.test")) << printed;
    const std::string xml = testReport(ws, "img-rust", "tool.test", "tool.test");
    for (const char* s : {"tool::tests::it_works", "tool::tests::stand_in", "/usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by /usr/bin/gcc"}) {
        EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
    }
    bool tested = false;
    for (const auto& j : inspectJobs("tool.test")) {
        if (j.kind != "rust.test") continue;
        tested = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), rootRustWithCxx(imageDigest())) << j.name;
    }
    EXPECT_TRUE(tested);
}

// Rule 3 for a rust.list job and the rust.test jobs it creates (RUST-002,
// parallel = true): the image's cargo metadata lists the packages with
// tests, and each is tested by the image's cargo; every one of these jobs
// is identified by the image's digest and its toolchains.
TEST_F(RootTest, SANDBOX008_ARustListJobAndTheTestJobsItCreatesRunTheImagesCargo) {
    rustWorkspace(ws);
    auto r = run({"tool.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "rust.list")) << printed;
    EXPECT_TRUE(ranJob(r, "rust.test tool")) << printed;
    const std::string xml = testReport(ws, "img-rust", "tool.test+parallel=true", "tool.test");
    for (const char* s : {"tool::tests::it_works", "/usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by /usr/bin/gcc"}) {
        EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
    }
    // The rust.list job, which jolt inspect shows (the jobs it creates
    // aren't declared jobs, ENGINE-009).
    int listed = 0;
    for (const auto& j : inspectJobs("tool.test:parallel=true")) {
        if (j.kind != "rust.list") continue;
        ++listed;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest()) << j.name;
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), rootRustWithCxx(imageDigest())) << j.name;
    }
    EXPECT_EQ(listed, 1);
    // Unchanged, the created rust.test job is found in the cache; its
    // fingerprint covers the image's digest (rule 4): another image lists
    // and tests the package again.
    r = run({"tool.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranJob(r, "rust.test tool")) << printed;
    write("image/Dockerfile", std::string(imageDockerfile) + cxxTools + rustTools + "ENV IMAGE_VAR=two\n");
    r = run({"tool.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranJob(r, "rust.list")) << printed;
    EXPECT_TRUE(ranJob(r, "rust.test tool")) << printed;
}

// ---- SANDBOX-008 S07 to S12, ENGINE-012 S07 and S08

// Rule 1 and S07: an image built with extract = true is published as
// rootfs/, without an archive, so it can't be a root; the error names the
// configuration and the task and says how to make it one.
TEST_F(RootTest, SANDBOX008_S07_AnExtractedImageCantBeARoot) {
    write("image/jolt.build", "task py.env {\n  use rule.oci.build\n  oci.extract = true\n}\n");
    auto r = run({"test"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the configuration \"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"py.env\" has no archive"), std::string::npos) << e;
    EXPECT_NE(e.find("as an OCI image archive"), std::string::npos) << e;
    EXPECT_NE(e.find("not as rootfs/ (rule.oci.build with oci.extract = true)"), std::string::npos) << e;
    // Without extract, the same image is a root.
    write("image/jolt.build", "task py.env {\n  use rule.oci.build\n}\n");
    r = run({"test"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// Rule 2 and S08: a job that Jolt performs itself, such as an http
// download, runs as Jolt on the machine, as in any configuration, not in
// the image; its fingerprint covers no image.
TEST_F(RootTest, SANDBOX008_S08_AJobJoltPerformsItselfRunsAsJoltNotInTheImage) {
    const std::string body = "the data\n";
    server = gopp::httptest::NewTLSServer(
        gopp::make_ptr<gopp::http::HandlerFunc>([body](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, body); }));
    auto sum = gopp::sha256::Sum256(body);
    std::string sha;
    for (auto c : sum) sha += std::format("{:02x}", static_cast<unsigned>(c));
    write("data/jolt.build", std::format("task data {{\n  use config.py-env\n  use rule.http.get {{\n    url     = \"{}/data.txt\"\n"
                                         "    sha256  = \"{}\"\n    extract = false\n  }}\n}}\n",
                                         server->URL.str(), sha));
    auto r = run({"data"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    bool found = false;
    for (const auto& rel : WalkTree(Join(ws, ".jolt/out/py-env/data"))) {
        if (rel.ends_with("data.txt")) found = ReadFile(Join(ws, ".jolt/out/py-env/data", rel)) == body;
    }
    EXPECT_TRUE(found) << printed;
    auto jobs = inspectJobs("data");
    ASSERT_FALSE(jobs.empty());
    for (const auto& j : jobs) {
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, "") << j.name;
    }
}

// Rule 3 and S09: LANG and TZ come from the image's ENV; the sandbox's
// LANG=C.UTF-8 and TZ=UTC apply only when the image sets none.
TEST_F(RootTest, SANDBOX008_S09_LangAndTzComeFromTheImage) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("LANG: C.UTF-8\nTZ: UTC\n"), std::string::npos) << report();
    write("image/Dockerfile", std::string(imageDockerfile) + "ENV LANG=en_US.UTF-8\n");
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("LANG: en_US.UTF-8\nTZ: UTC\n"), std::string::npos) << report();
    write("image/Dockerfile", std::string(imageDockerfile) + "ENV LANG=en_US.UTF-8 TZ=Europe/Stockholm\n");
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("LANG: en_US.UTF-8\nTZ: Europe/Stockholm\n"), std::string::npos) << report();
}

// Rule 2 and S10: a job in an image reads the image's own /etc/passwd and
// /etc/group, not files that list only the user jolt.
TEST_F(RootTest, SANDBOX008_S10_AJobInAnImageSeesTheImagesUsersAndGroups) {
    write("image/passwd", "root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:app:/home/app:/bin/sh\n");
    write("image/group", "root:x:0:\napp:x:1000:\n");
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY passwd /etc/passwd\nCOPY group /etc/group\n");
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("users: root app\n"), std::string::npos) << report();
    // An image without them has none.
    write("image/Dockerfile", imageDockerfile);
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(report().find("users: (no /etc/passwd)\n"), std::string::npos) << report();
}

// Rule 6 and S12: a worker given a job in an image whose description names
// no C/C++ toolchain (JobDescription.root_toolchain), as a client of
// another Jolt version sends it, fails the job if it uses one, naming the
// job and the image's digest, and doesn't look the drivers up itself. The
// worker's run request says so with root_toolchain_given and none
// (dist::PrepareJob, tests/dist/wire_test.cpp); this is the executor the
// worker runs it with.
TEST_F(RootTest, SANDBOX008_S12_AJobInAnImageWithoutItsCToolchainFailsOnAWorker) {
    write("image/Dockerfile", std::string(imageDockerfile) +
                                  "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n");
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string digest = imageDigest();
    // The image's artifact, by the fingerprint of the job that built it.
    std::string imageFp;
    for (const auto& rel : WalkTree(Join(cache, "artifacts"))) {
        if (rel.ends_with("/py.env.digest")) imageFp = rel.substr(3, 64);
    }
    ASSERT_EQ(imageFp.size(), 64u);
    jolt::ident::Digest fp{};
    for (std::size_t k = 0; k < fp.size(); ++k) fp[k] = static_cast<std::uint8_t>(std::stoi(imageFp.substr(2 * k, 2), nullptr, 16));
    auto opened = jolt::cache::LocalCache::Open(cache);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened));
    auto& lc = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
    CpuSlots cpus(Join(base, "cpus"));
    Executor exec(ws, lc, cpus, [](const std::string&, const std::string&) -> std::optional<jolt::dsl::HostDef> { return std::nullopt; },
                  [](const std::string&) {});
    exec.KeepIndexUnchanged();
    // A job that runs the configuration's C driver, ${toolchain.cc}.
    jolt::dsl::DeclaredJob job;
    job.id = "worker#1";
    job.kind = "job";
    job.file = "ext@py-env";
    job.inputs.push_back(jolt::dsl::Value::Path("ext/ext.c"));
    job.outputs = {"ext.o"};
    jolt::dsl::Value cc = jolt::dsl::Value::String("");
    cc.segments.clear();
    cc.segments.emplace_back(jolt::dsl::Segment::Kind::placeholder, "toolchain.cc");
    job.run = {cc, jolt::dsl::Value::String("-c"), jolt::dsl::Value::Path("ext/ext.c")};
    job.resources.cpus = 1;
    job.resources.timeout = 120;
    write("ext/ext.c", "int main(void) { return 0; }\n");
    jolt::dsl::Config cfg;
    cfg.name = "py-env";
    cfg.attrs["os"] = jolt::dsl::Value::String("linux");
    cfg.attrs["arch"] = jolt::dsl::Value::String("amd64");
    cfg.attrs["toolchain"] = jolt::dsl::Value::String("gcc");
    cfg.exec_os = "linux";
    cfg.exec_arch = "amd64";
    RunRequest req;
    req.job = &job;
    req.config = &cfg;
    req.name = "ext@py-env job ext.o";
    req.task = "ext";
    req.task_dir = "ext";
    req.producers[imageFp] = fp;
    RootImage root;
    root.archive = jolt::dsl::Value::Generated(imageFp, "");
    root.known_digest = digest;
    req.root = root;
    req.root_toolchain_given = true;  // and none
    req.inspect = true;
    req.lookup_only = true;
    auto res = exec.Run(req);
    ASSERT_TRUE(res.error) << "the compile ran without a C/C++ toolchain";
    EXPECT_NE(res.error->find("ext@py-env job ext.o"), std::string::npos) << *res.error;
    EXPECT_NE(res.error->find(digest), std::string::npos) << *res.error;
    EXPECT_NE(res.error->find("names no C/C++ toolchain"), std::string::npos) << *res.error;
    // With the drivers the client found, the same request computes its
    // fingerprint (S11).
    req.root_toolchain = RootDrivers{"gcc", "/usr/bin/gcc", "/usr/bin/g++", "/usr/bin/ar"};
    res = exec.Run(req);
    EXPECT_FALSE(res.error) << *res.error;
}

// ENGINE-012 rule 1 and S07: jolt clean --yes removes the roots of images
// that no job uses, and keeps one that a running job uses, naming its
// directory.
TEST_F(RootTest, ENGINE012_S07_RemovingEverythingKeepsTheImageRootARunningJobUses) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string first = imageDigest().substr(7);
    write("image/Dockerfile", std::string(imageDockerfile) + "ENV IMAGE_VAR=two\n");
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto roots = ReadDirNames(Join(cache, "roots"));
    ASSERT_EQ(roots.size(), 2u);
    const std::string second = roots[0] == first ? roots[1] : roots[0];
    // A running build's job staged in the second.
    auto opened = jolt::cache::LocalCache::Open(cache);
    auto& lc = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
    auto use = lc.UseRoot(second);
    ASSERT_TRUE(use);
    jolt::cli::CleanOptions o;
    o.yes = true;
    o.cache_dir = cache;
    gopp::bytes::Buffer out, err;
    ASSERT_EQ(jolt::cli::Clean(o, ws, out, err), 0) << out.String().str() << err.String().str();
    EXPECT_FALSE(Exists(Join(cache, "roots", first)));
    EXPECT_TRUE(IsRegular(Join(cache, "roots", second, "rootfs/usr/bin/python3")));
    const std::string said = out.String().str();
    EXPECT_NE(said.find("kept the image root " + Join(cache, "roots", second) + ", which a running job uses"), std::string::npos) << said;
    use.reset();
}

// ENGINE-012 rule 3 and S08: jolt clean <request> removes the artifacts of
// the task's jobs, and no image root, which serves every job of an image
// whatever its task.
TEST_F(RootTest, ENGINE012_S08_RemovingOneTasksResultsKeepsTheImageRoots) {
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto fps = instance(r, "test@py-env")->fingerprints;
    ASSERT_FALSE(fps.empty());
    const std::string root = Join(cache, "roots", imageDigest().substr(7));
    ASSERT_TRUE(IsRegular(Join(root, "rootfs/usr/bin/python3")));
    jolt::cli::CleanOptions o;
    o.cache_dir = cache;
    o.requests = {"test"};
    gopp::bytes::Buffer out, err;
    ASSERT_EQ(jolt::cli::Clean(o, ws, out, err), 0) << out.String().str() << err.String().str();
    for (const auto& fp : fps) EXPECT_FALSE(IsDir(Join(cache, "artifacts", fp.substr(0, 2), fp))) << fp;
    EXPECT_TRUE(IsRegular(Join(root, "rootfs/usr/bin/python3")));
    // The next build runs the job again in the same root, without
    // unpacking it again.
    const long long unpacked = ModTime(Join(root, "config.json"));
    r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "test@py-env ").size(), 1u) << printed;
    EXPECT_EQ(ModTime(Join(root, "config.json")), unpacked);
}

// RUST-001 rule 8 and S10: inside an image, a rust job that cross-compiles
// links its build scripts with cc on the image's PATH, cargo's default (no
// linker set for the host triple), not with the host configuration's
// toolchain, whose identity doesn't count in its fingerprint; it links the
// program with the image's gcc.
TEST_F(RootTest, RUST001_S10_InsideAnImageBuildScriptsAreLinkedWithTheImagesCcWhenCrossCompiling) {
    write("jolt.workspace", std::string(workspaceText) + "config img-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n"
                                                         "  toolchain = [\"gcc13\", \"rust\"]\n  root      = task py.env\n"
                                                         "  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n  }\n}\n");
    write("image/marker", "\n");
    write("image/Dockerfile", std::string(imageDockerfile) + cxxTools + "COPY --chmod=755 fake /usr/bin/cc\n" + rustTools +
                                  "COPY marker /usr/lib/rustlib/aarch64-unknown-linux-gnu/lib/marker\n");
    write("tool/jolt.build", "task tool {\n  use config.img-arm64\n  use rule.rust.executable\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/build.rs", "fn main() {}\n");
    write("tool/src/main.rs", "fn main() {}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string program = Join(ws, ".jolt/out/img-arm64/tool/bin/tool");
    ASSERT_TRUE(IsRegular(program)) << printed;
    EXPECT_EQ(ReadFile(program), "built by /usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by (none)\n"
                                 "for aarch64-unknown-linux-gnu linked by /usr/bin/gcc\n");
    bool built = false;
    for (const auto& j : inspectJobs("tool")) {
        if (j.kind != "rust.build") continue;
        built = true;
        ASSERT_TRUE(j.influences) << j.name;
        EXPECT_EQ(j.influences->root, imageDigest());
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("root-rust-toolchain");
        e.String(imageDigest());
        e.String("/usr/bin/rustc");
        e.String("/usr/bin/cargo");
        e.String("/usr");
        e.String("1.80.0");
        e.String("x86_64-unknown-linux-gnu");
        const auto want = jolt::ident::RustJobIdentity(h.Final(), "aarch64-unknown-linux-gnu", rootCxx(imageDigest(), "/usr/bin/g++", "/usr/bin/gcc"),
                                                       std::nullopt);
        EXPECT_EQ(jolt::ident::Hex(j.influences->toolchain), jolt::ident::Hex(want)) << j.name;
    }
    EXPECT_TRUE(built);
}

// ---- RUST-001 S07 and S08, with the program of the images as rustc and
// cargo outside any image

namespace {

// Sets PATH for a test, and restores it.
struct PathFirst {
    std::string old;
    explicit PathFirst(const std::string& dir) : old(gopp::os::Getenv("PATH").view()) { gopp::os::Setenv("PATH", dir + jolt::testing::PathSep + old); }
    ~PathFirst() { gopp::os::Setenv("PATH", old); }
};

}  // namespace

class RustLinkTest : public RootTest {
protected:
    std::string rustc, cargo, sysroot;
    std::unique_ptr<PathFirst> path;

    void SetUp() override {
        RootTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        // rustc and cargo at <base>/rust/bin, its sysroot <base>/rust with
        // the standard libraries of both targets, first on PATH.
        sysroot = Join(base, "rust");
        rustc = Join(sysroot, "bin/rustc");
        cargo = Join(sysroot, "bin/cargo");
        MkdirAll(Join(sysroot, "bin"));
        for (const auto& p : {rustc, cargo}) {
            ASSERT_TRUE(CopyFile(fake, p));
            ASSERT_TRUE(Chmod(p, 0755));
        }
        for (const char* t : {"x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu"}) {
            WriteFile(Join(sysroot, std::string("lib/rustlib/") + t + "/lib/marker"), "\n");
        }
        path = std::make_unique<PathFirst>(Join(sysroot, "bin"));
        write("jolt.workspace", std::string(workspaceText) + "config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                                                             "  toolchain = [\"gcc\", \"rust\"]\n}\n"
                                                             "config linux-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n"
                                                             "  toolchain = [\"gcc\", \"rust\"]\n  exec {\n    os   = \"linux\"\n"
                                                             "    arch = \"amd64\"\n  }\n}\n");
        // The builtin configuration host links the build scripts when
        // cross-compiling, with a toolchain that targets rustc's host
        // triple, x86_64-unknown-linux-gnu (RUST-001 rule 8): gcc, unless
        // it targets another triple, as the Nix shell's gcc for musl does;
        // then the glibc gcc the shell has as x86_64-unknown-linux-gnu-gcc,
        // named with host_toolchain (DSL-011), and its configuration
        // linux-amd64-gnu.
        auto machine = jolt::ident::Output({"gcc", "-dumpmachine"});
        std::string target = machine ? *machine : std::string();
        while (!target.empty() && (target.back() == '\n' || target.back() == ' ')) target.pop_back();
        if (!jolt::ident::TriplesMatch(target, "x86_64-unknown-linux-gnu")) {
            auto gnu = OnPath("x86_64-unknown-linux-gnu-gcc");
            if (!gnu) GTEST_SKIP() << "gcc targets " << target << ", and there is no x86_64-unknown-linux-gnu-gcc for the configuration host";
            const std::string gcc = Canonical(*gnu);
            write("rules/host.rules", "toolchain gnu : gcc {\n  cc  = \"" + gcc + "\"\n  cxx = \"" + Join(Dir(gcc), "g++") + "\"\n}\n");
            std::string text = ReadFile(Join(ws, "jolt.workspace"));
            text.replace(text.find("  rules          = \"rules\"\n"), 0, "  host_toolchain = \"gnu\"\n");
            text += "config linux-amd64-gnu {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gnu\"\n}\n";
            write("jolt.workspace", text);
            hostConfig = "linux-amd64-gnu";
        }
        write("tool/jolt.build", "task tool {\n  use rule.rust.executable\n}\n");
        write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
        write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
        write("tool/build.rs", "fn main() {}\n");
        write("tool/src/main.rs", "fn main() {}\n");
    }
    void TearDown() override {
        path.reset();
        RootTest::TearDown();
    }
    // The configuration whose C/C++ toolchain is the builtin configuration
    // host's.
    std::string hostConfig = "linux-amd64-gcc";
    // The identity of the toolchain of the builtin configuration host: that
    // of app's compile in hostConfig.
    jolt::ident::Digest hostIdentity() {
        if (hostConfig == "linux-amd64-gcc") return gccIdentity();
        // Inspected, not built: app links statically, which the glibc gcc
        // can't.
        for (const auto& j : inspectJobs("app@" + hostConfig)) {
            if (j.kind == "cxx.compile" && j.influences) return j.influences->toolchain;
        }
        ADD_FAILURE() << "no compile of app@" << hostConfig;
        return {};
    }
    // The identity of the rust toolchain, as Jolt computes it (RUST-001).
    jolt::ident::Digest rustIdentity() {
        jolt::ident::WorkspaceIndex index(Join(base, "index-ws"), Join(base, "index"));
        auto t = jolt::ident::DiscoverRust(rustc, cargo, index, Join(base, "rust-cache"));
        EXPECT_TRUE(std::holds_alternative<jolt::ident::RustToolchain>(t)) << std::get<std::string>(t);
        return t.index() ? jolt::ident::Digest{} : std::get<jolt::ident::RustToolchain>(t).identity;
    }
    // The identity of gcc, the toolchain of linux-amd64-gcc, of linux-amd64
    // and linux-arm64, and of the builtin configuration host: that of app's
    // compile.
    jolt::ident::Digest gccIdentity() {
        auto r = run({"app"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        for (const auto& j : inspectJobs("app")) {
            if (j.kind == "cxx.compile" && j.influences) return j.influences->toolchain;
        }
        ADD_FAILURE() << "no compile of app";
        return {};
    }
    // The rust.build job's toolchain identity, as jolt inspect gives it.
    jolt::ident::Digest buildIdentity(const std::string& request) {
        for (const auto& j : inspectJobs(request)) {
            if (j.kind == "rust.build" && j.influences) return j.influences->toolchain;
        }
        ADD_FAILURE() << "no rust.build job of " << request;
        return {};
    }
    static jolt::ident::Digest withCxx(const jolt::ident::Digest& rust, const std::string& target, const jolt::ident::Digest& cxx) {
        jolt::ident::Hasher h;
        jolt::ident::Encoder e(h);
        e.Field("rust-cxx-toolchains");
        e.Bytes(jolt::ident::RustTargetIdentity(rust, target));
        e.Bytes(cxx);
        return h.Final();
    }
};

// Rules 5 and 7 and S07: without cc, the configuration's C/C++ toolchain
// still links the program, as cargo's linker (its C driver), without CC,
// CXX or AR, and its identity counts in the job's fingerprint.
TEST_F(RustLinkTest, RUST001_S07_WithoutCcTheCToolchainStillLinksTheProgram) {
    const jolt::ident::Digest gcc = gccIdentity();
    auto r = run({"tool@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string program = ReadFile(Join(ws, ".jolt/out/linux-amd64/tool/bin/tool"));
    const std::string prefix = "built by " + cargo + " 1.80.0 with " + rustc + ", linked by /";
    EXPECT_TRUE(program.starts_with(prefix)) << program;
    EXPECT_EQ(program.find("(none)"), std::string::npos) << program;
    // Not cross-compiling: one linker, the configuration's.
    EXPECT_EQ(program.find("for aarch64"), std::string::npos) << program;
    EXPECT_EQ(jolt::ident::Hex(buildIdentity("tool@linux-amd64")), jolt::ident::Hex(withCxx(rustIdentity(), "x86_64-unknown-linux-gnu", gcc)));
}

// Rules 7 and 8 and S08: cross-compiling for aarch64 on an amd64 machine,
// the build scripts are linked with the C driver of the toolchain of the
// builtin configuration host, as cargo's linker for the host triple, and
// the program with the configuration's; the fingerprint covers both C/C++
// toolchains' identities.
TEST_F(RustLinkTest, RUST001_S08_BuildScriptsAreLinkedWithTheHostConfigurationsToolchainWhenCrossCompiling) {
    const jolt::ident::Digest gcc = gccIdentity();
    const jolt::ident::Digest host = hostIdentity();
    auto r = run({"tool@linux-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string program = ReadFile(Join(ws, ".jolt/out/linux-arm64/tool/bin/tool"));
    // The host triple's linker, then the target's.
    const std::string prefix = "built by " + cargo + " 1.80.0 with " + rustc + ", linked by ";
    ASSERT_TRUE(program.starts_with(prefix)) << program;
    const std::string hostLinker = program.substr(prefix.size(), program.find('\n') - prefix.size());
    EXPECT_TRUE(hostLinker.starts_with("/")) << program;
    // With host_toolchain, its C driver (RUST-001 S12, DSL-011).
    if (hostConfig != "linux-amd64-gcc") {
        EXPECT_EQ(hostLinker, Canonical(*OnPath("x86_64-unknown-linux-gnu-gcc"))) << program;
    }
    EXPECT_NE(program.find("\nfor aarch64-unknown-linux-gnu linked by /"), std::string::npos) << program;
    const jolt::ident::Digest expected = jolt::ident::RustHostLinkerIdentity(withCxx(rustIdentity(), "aarch64-unknown-linux-gnu", gcc), host);
    EXPECT_EQ(jolt::ident::Hex(buildIdentity("tool@linux-arm64")), jolt::ident::Hex(expected));
}

// Rule 8 and S13: the toolchain of the configuration host must target
// rustc's host triple. Here rustc's host triple is
// riscv64gc-unknown-linux-gnu, so building for x86_64-unknown-linux-gnu
// cross-compiles, and the host's toolchain, which targets x86_64, can't link
// the build scripts: the build fails before the job runs, naming the job,
// the toolchain and both triples.
TEST_F(RustLinkTest, RUST001_S13_AHostToolchainForAnotherTripleThanRustcsHostIsAnError) {
    WriteFile(Join(sysroot, "host-triple"), "riscv64gc-unknown-linux-gnu\n");
    auto r = run({"tool@linux-amd64"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    const std::string toolchain = hostConfig == "linux-amd64-gcc" ? "\"gcc\"" : "\"gnu\"";
    for (const std::string& s : {std::string("rust.build tool"), toolchain, std::string("riscv64gc-unknown-linux-gnu"), std::string("targets x86_64-"),
                                 std::string("host_toolchain")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64/tool/bin/tool")));
}

// A root task that publishes an image index (DOCKER-006 rule 6): the jobs
// run in its image of the configuration's platform, whose digest their
// fingerprints cover; an index without that platform is an error.
TEST_F(RootTest, DOCKER006_ARootTasksIndexGivesTheImageOfTheConfigurationsPlatform) {
    write("image/jolt.build", "task py.env {\n  use rule.oci.build { platforms = [\"linux/arm64\", \"linux/amd64\"] }\n}\n");
    auto r = run({"test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string rep = report();
    EXPECT_NE(rep.find("program: app ran\n"), std::string::npos) << rep;
    // Unpacked under the digest of the index's digest and the platform;
    // the jobs cover the image's digest, not the index's.
    const std::string index = imageDigest();
    ASSERT_TRUE(index.starts_with("sha256:")) << index;
    EXPECT_TRUE(IsRegular(Join(cache, "roots", jolt::oci::DigestOf(index + "@linux/amd64").substr(7), "rootfs/usr/bin/python3")));
    const std::string root = rootOf("test");
    EXPECT_TRUE(root.starts_with("sha256:")) << root;
    EXPECT_NE(root, index);
}

TEST_F(RootTest, DOCKER006_ARootTasksIndexWithoutTheConfigurationsPlatformIsAnError) {
    write("image/jolt.build", "task py.env {\n  use rule.oci.build { platforms = [\"linux/arm64\"] }\n}\n");
    auto r = run({"test"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (std::string s : {"py-env", "py.env", "linux/amd64", "it has linux/arm64"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// IDE-002 rule 8 and S09: jolt compdb of a compile inside an image names
// the image's driver and include directories below its root, placed under
// .jolt/compdb/<config>/root/ from the local cache's root of its digest.
TEST_F(RootTest, IDE002_S09_PathsInsideAConfigurationsImageArePlacedUnderItsRoot) {
    write("image/Dockerfile", std::string(imageDockerfile) + "COPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\n"
                                                             "COPY --chmod=755 fake /usr/bin/ar\nCOPY stdio.h /usr/include/stdio.h\n");
    write("image/stdio.h", "#pragma once\nint puts(const char*);\n");
    write("ext/jolt.build", "task ext {\n  use rule.cxx.executable\n  cxx.sources = [\"ext.c\"]\n}\n");
    write("ext/ext.c", "#include <stdio.h>\nint main(void) { return puts(\"x\"); }\n");
    printed.clear();
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"ext@py-env"};
    o.cache_dir = cache;
    o.print = [this](const std::string& s) { printed += s; };
    o.compdb = "";
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    gopp::json::Value v;
    ASSERT_FALSE(gopp::json::Unmarshal(db, &v)) << db;
    ASSERT_TRUE(v.IsArray()) << db;
    ASSERT_EQ(v.size(), 1u) << db;
    std::vector<std::string> args;
    for (const auto& a : v.AsArray()[0]["arguments"].AsArray()) args.push_back(a.AsString().str());
    const std::string placed = Join(ws, ".jolt/compdb/py-env/root");
    ASSERT_FALSE(args.empty()) << db;
    EXPECT_EQ(args[0], Join(placed, "usr/bin/gcc")) << db;
    EXPECT_TRUE(IsRegular(args[0]));
    // A gcc toolchain's entry: -nostdinc, no clang options (rule 7).
    ASSERT_GE(args.size(), 2u) << db;
    EXPECT_EQ(args[1], "-nostdinc") << db;
    for (const auto& a : args) EXPECT_TRUE(!a.starts_with("--target") && a != "-nostdlibinc") << a << "\n" << db;
    bool isystem = false;
    for (std::size_t k = 0; k + 1 < args.size(); ++k) isystem = isystem || (args[k] == "-isystem" && args[k + 1] == Join(placed, "usr/include"));
    EXPECT_TRUE(isystem) << db;
    EXPECT_TRUE(IsRegular(Join(placed, "usr/include/stdio.h")));
    // The workspace's paths stay where they are.
    EXPECT_EQ(v.AsArray()[0]["file"].AsString().str(), Join(ws, "ext/ext.c")) << db;
    // The root's files are the local cache's, placed as in ENGINE-004
    // rule 15, not unpacked again.
    const std::string digest = imageDigest();
    ASSERT_TRUE(digest.starts_with("sha256:")) << digest;
    EXPECT_EQ(ReadFile(Join(placed, "usr/include/stdio.h")), ReadFile(Join(cache, "roots", digest.substr(7), "rootfs/usr/include/stdio.h")));
    // No compile ran.
    for (const auto& j : r.jobs) EXPECT_FALSE(j.kind == "job" && j.name.find("cxx.compile") != std::string::npos) << j.name;
}
