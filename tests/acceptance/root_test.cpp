// End-to-end tests of a configuration whose jobs run inside an image,
// root = task <image> (SANDBOX-008): the image is built with rule.oci.build
// from a small static program the test builds first, which plays python3,
// gcc, g++ and ar inside it, so that no registry or network is needed.
#include "acceptance/image_program.hpp"
#include "cache/local.hpp"
#include "cli/clean.hpp"
#include "engine/session.hpp"
#include "ident/hash.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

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

class RootTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    static std::string fake;  // the image's program, built once

    static void SetUpTestSuite() {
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
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ to build the image's program with";
        ASSERT_FALSE(fake.empty()) << "the image's program wasn't built";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "root-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult run(const std::vector<std::string>& requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = requests;
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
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
