// End-to-end tests of the python toolchain with packages pinned by their
// hashes (PYTHON-001) and of rule.pytest (PYTHON-002), through the build
// session on real workspaces with the machine's python3. The package index
// is implemented in the test program (HTTPS with a test certificate,
// through a transport that trusts it), never the internet: it serves wheels
// the tests make, and for rule.pytest the wheels of pytest and what it
// requires, which shell.nix fetches and names in JOLT_TEST_PYTHON_PYTEST.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string zipOf(const std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto w = gopp::make_ptr<gopp::zip::Writer>(buf);
    for (const auto& [name, text] : files) {
        auto [fw, err] = w->Create(name);
        EXPECT_FALSE(err);
        EXPECT_FALSE(gopp::io::WriteString(*fw, text).second);
    }
    EXPECT_FALSE(w->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string sha256(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

// A pure Python wheel of the package name at version: its module name
// with GREETING = "<name> <version>", and its metadata, with requires as
// its Requires-Dist.
std::string wheelOf(const std::string& name, const std::string& version, const std::vector<std::string>& requires_dist = {}) {
    std::string meta = std::format("Metadata-Version: 2.1\nName: {}\nVersion: {}\n", name, version);
    for (const auto& r : requires_dist) meta += "Requires-Dist: " + r + "\n";
    const std::string info = std::format("{}-{}.dist-info", name, version);
    return zipOf({{name + "/__init__.py", std::format("GREETING = \"{} {}\"\n", name, version)},
                  {info + "/METADATA", meta},
                  {info + "/WHEEL", "Wheel-Version: 1.0\nGenerator: jolt-tests\nRoot-Is-Purelib: true\nTag: py3-none-any\n"},
                  {info + "/RECORD", ""}});
}

// What python3 -I -S -c code prints, or nothing.
std::optional<std::string> python(const std::string& code) {
    auto exe = OnPath("python3");
    if (!exe) return std::nullopt;
    auto [out, err] = gopp::os::exec::Command(*exe, "-I", "-S", "-c", code)->Output();
    if (err) return std::nullopt;
    std::string s(gopp::asStringView(out));
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

class PythonToolchainTest : public WorkspaceTest {
protected:
    std::string version, minor;  // the machine's python3: 3.12.4 and 3.12
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::optional<std::string> index;           // the client's PIP_INDEX_URL; the server's /simple if unset

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto v = python("import platform; print(platform.python_version())");
        if (!v) GTEST_SKIP() << "no python3 on PATH";
        version = *v;
        minor = version.substr(0, version.find('.', version.find('.') + 1));
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                requested.push_back(r.URL.Path.str());
                if (auto it = served.find(r.URL.Path.str()); it != served.end()) {
                    body = it->second;
                    found = true;
                }
            }
            if (!found) {
                w.WriteHeader(404);
                gopp::io::WriteString(w, "not found");
                return;
            }
            gopp::io::WriteString(w, body);
        }));
        makeWorkspace("pytoolchain-");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "py"]
}
config linux-amd64-old {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "pyold"]
}
config linux-amd64-plain {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        toolchains(minor);
        // The task gen, whose python job imports hello and writes what it
        // greets with.
        write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["greeting.txt"]
    run     = python {
      import hello
      (out / "greeting.txt").write_text(hello.GREETING)
    }
  }
  export gen { files = outputs(".txt") }
}
)");
        write("gen/jolt.build", "task gen {\n  use rule.gen\n}\n");
        package("hello", "1.0");
        package("hello", "0.9");
        lock("rules/requirements.lock", {{"hello", "1.0"}});
        lock("rules/requirements-old.lock", {{"hello", "0.9"}});
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void toolchains(const std::string& v, const std::string& more = {}) {
        write("rules/toolchains.rules", std::format("toolchain py : python {{\n  version  = \"{}\"\n  packages = \"requirements.lock\"\n}}\n"
                                                    "toolchain pyold : python {{\n  version  = \"{}\"\n  packages = \"requirements-old.lock\"\n}}\n{}",
                                                    v, v, more));
    }
    // The wheels of each package, by file name, and the index's pages.
    std::map<std::string, std::string> wheels;
    std::map<std::string, std::vector<std::string>> files;  // by package: its files
    void serve(const std::string& name, const std::string& file, const std::string& bytes, bool fragment = true) {
        served["/files/" + file] = bytes;
        auto& list = files[name];
        list.push_back(std::format("<a href=\"/files/{}{}\">{}</a>", file, fragment ? "#sha256=" + sha256(bytes) : std::string(), file));
        std::string page = "<!DOCTYPE html><html><body>\n";
        for (const auto& l : list) page += l + "<br/>\n";
        served["/simple/" + name + "/"] = page + "</body></html>\n";
    }
    void package(const std::string& name, const std::string& v, const std::vector<std::string>& requires_dist = {}) {
        const std::string file = std::format("{}-{}-py3-none-any.whl", name, v);
        wheels[file] = wheelOf(name, v, requires_dist);
        serve(name, file, wheels[file]);
    }
    void lock(const std::string& rel, const std::vector<std::pair<std::string, std::string>>& pins) {
        std::string text = "# pinned by their hashes\n";
        for (const auto& [name, v] : pins) {
            text += std::format("{}=={} \\\n    --hash=sha256:{}\n", name, v, sha256(wheels.at(std::format("{}-{}-py3-none-any.whl", name, v))));
        }
        write(rel, text);
    }
    // jolt build --audit (SANDBOX-011): a test that expects a sandbox
    // violation asks for an audit.
    std::optional<bool> audit;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        {
            std::lock_guard lock(mu);
            requested.clear();
        }
        SessionOptions o;
        o.audit = audit;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.pip_index_url = index.value_or(server->URL.str() + "/simple");
        return RunSession(o);
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    std::string greeting(const std::string& config = "linux-amd64") const {
        std::string p = Join(ws, ".jolt/out", config, "gen/gen/greeting.txt");
        return IsRegular(p) ? ReadFile(p) : std::string("(no ") + p + ")";
    }
    static std::vector<std::string> fingerprints(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name == instance) return i.fingerprints;
        }
        return {};
    }
    std::size_t count(const std::string& what) const {
        std::size_t n = 0;
        for (std::size_t at = printed.find(what); at != std::string::npos; at = printed.find(what, at + 1)) ++n;
        return n;
    }
    std::string logs() const {
        std::string s;
        for (const auto& rel : WalkTree(Join(ws, ".jolt/log"))) {
            if (IsRegular(Join(ws, ".jolt/log", rel))) s += ReadFile(Join(ws, ".jolt/log", rel));
        }
        return s;
    }
};

// Why a task of a test can't provide a copy of the machine's interpreter, if
// it can't: in a framework build, as Homebrew's and python.org's for macOS,
// python3 only starts the program of the framework's application.
std::optional<std::string> interpreterCantBeCopied() {
    if (!OnMacOS) return std::nullopt;
    auto python3 = OnPath("python3");
    if (!python3) return "python3 isn't on PATH";
    auto framework = jolt::ident::Output({*python3, "-c", "import sysconfig; print(sysconfig.get_config_var('PYTHONFRAMEWORK') or '')"});
    if (framework && *framework != "\n") return "the machine's python3 is a framework build, which isn't one program";
    return std::nullopt;
}

}  // namespace

TEST_F(PythonToolchainTest, PYTHON001_S01_APythonJobImportsAPackageOfTheConfigurationsPythonToolchain) {
    auto r = run({"gen@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    // One python.wheels job fetches the wheel, and no other file.
    EXPECT_EQ(requests(), (std::vector<std::string>{"/simple/hello/", "/files/hello-1.0-py3-none-any.whl"}));
    EXPECT_EQ(count("succeeded py@linux-amd64 python.wheels"), 1u) << printed;
    EXPECT_EQ(count("succeeded py@linux-amd64 python.venv"), 1u) << printed;
    EXPECT_EQ(greeting(), "hello 1.0");
}

TEST_F(PythonToolchainTest, PYTHON001_S02_TwoConfigurationsWithDifferentPackagesBuildSideBySide) {
    auto r = run({"gen@linux-amd64", "gen@linux-amd64-old"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("python.venv ("), 2u) << printed;
    EXPECT_EQ(greeting("linux-amd64"), "hello 1.0");
    EXPECT_EQ(greeting("linux-amd64-old"), "hello 0.9");
    auto a = fingerprints(r, "gen@linux-amd64"), b = fingerprints(r, "gen@linux-amd64-old");
    ASSERT_FALSE(a.empty());
    ASSERT_FALSE(b.empty());
    EXPECT_NE(a.front(), b.front());
}

TEST_F(PythonToolchainTest, PYTHON001_S03_TheEnvironmentIsFoundInTheCacheWhileTheInterpreterAndPackagesAreUnchanged) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed << logs();
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["greeting.txt"]
    run     = python {
      import hello
      (out / "greeting.txt").write_text(hello.GREETING.upper())
    }
  }
  export gen { files = outputs(".txt") }
}
)");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(greeting(), "HELLO 1.0");
    EXPECT_TRUE(requests().empty());
    EXPECT_EQ(count("python.wheels ("), 0u) << printed;
    EXPECT_EQ(count("python.venv ("), 0u) << printed;
    // A change of the packages file fetches again.
    write("rules/requirements.lock", ReadFile(Join(ws, "rules/requirements.lock")) + "\n");
    r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(requests().empty());
}

TEST_F(PythonToolchainTest, PYTHON001_S04_AWheelWhoseHashIsntInThePackagesFileFailsTheJob) {
    const std::string expected = sha256(wheels.at("hello-1.0-py3-none-any.whl"));
    const std::string other = wheelOf("hello", "1.0", {"other-thing"});
    // Served without a hash on the index's page: the fetched file is checked.
    files.erase("hello");
    serve("hello", "hello-1.0-py3-none-any.whl", other, false);
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("py@linux-amd64 python.wheels"), std::string("hello 1.0"), expected, sha256(other)}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(count("python.venv"), 0u) << printed;
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64/gen/gen/greeting.txt")));
}

TEST_F(PythonToolchainTest, PYTHON001_S05_ARequirementThatIsntPinnedIsAnEvaluationError) {
    write("rules/requirements.lock",
          std::format("hello>=1.0 --hash=sha256:{}\n", sha256(wheels.at("hello-1.0-py3-none-any.whl"))));
    auto r = run({"gen"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("rules/requirements.lock:1"), std::string("\"hello>=1.0\""), std::string("==")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_TRUE(requests().empty());
}

TEST_F(PythonToolchainTest, PYTHON001_S06_APackageWithOnlyASourceDistributionIsRefused) {
    const std::string sdist = "not really a tar.gz";
    serve("hello", "hello-1.0.tar.gz", sdist);
    write("rules/requirements.lock", std::format("hello==1.0 --hash=sha256:{}\n", sha256(sdist)));
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("hello 1.0"), std::string("source distributions aren't built"), std::string("-none-any"), std::string("cp")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    // Nothing but the index's page is fetched.
    EXPECT_EQ(requests(), (std::vector<std::string>{"/simple/hello/"}));
}

TEST_F(PythonToolchainTest, PYTHON001_S07_WithoutAPythonToolchainPythonJobsRunHostPython3) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["greeting.txt"]
    run     = python {
      import sys
      (out / "greeting.txt").write_text(f"{sys.flags.isolated} {sys.flags.no_site} {sys.flags.dont_write_bytecode}")
    }
  }
  export gen { files = outputs(".txt") }
}
)");
    auto r = run({"gen@linux-amd64-plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("python.wheels"), 0u) << printed;
    EXPECT_EQ(count("python.venv"), 0u) << printed;
    EXPECT_EQ(greeting("linux-amd64-plain"), "1 1 1");
    EXPECT_TRUE(requests().empty());
}

TEST_F(PythonToolchainTest, PYTHON001_S08_AnInterpreterOfAnotherVersionIsNotUsed) {
    toolchains("2.7");
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 2) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"py\""), std::string("2.7"), version}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_TRUE(requests().empty());
}

TEST_F(PythonToolchainTest, PYTHON001_S09_ATaskProvidesTheInterpreter) {
    if (auto why = interpreterCantBeCopied()) GTEST_SKIP() << *why;
    // The environment's pyvenv.cfg names the interpreter where the
    // python.venv job saw it, which is where every job sees it only at the
    // fixed paths of SANDBOX-001 rule 18: not when the tests run in a job
    // of another Jolt's (jolt.verify), whose directories are below /jolt.
    if (base.starts_with("/jolt/")) GTEST_SKIP() << "the jobs' directories aren't at their fixed paths below " << base;
    write("jolt.workspace", ReadFile(Join(ws, "jolt.workspace")) + R"(config linux-amd64-embed {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "pyembed"]
}
)");
    toolchains(minor, "toolchain pyembed : python {\n  task     = pybuild\n  packages = \"requirements.lock\"\n}\n");
    // pybuild "builds CPython": a copy of the machine's interpreter and its
    // standard library, as install/bin/python3 and install/lib/pythonX.Y.
    write("rules/pybuild.rules", R"(rule pybuild {
  job {
    outputs = ["install/"]
    run     = python {
      import os, shutil, sys, sysconfig
      inst = out / "install"
      (inst / "bin").mkdir(parents=True)
      shutil.copyfile(os.path.realpath(sys.executable), inst / "bin" / "python3")
      os.chmod(inst / "bin" / "python3", 0o755)
      lib = inst / "lib" / ("python%d.%d" % sys.version_info[:2])
      skip = shutil.ignore_patterns("site-packages", "dist-packages", "__pycache__", "test", "tests", "idlelib", "tkinter", "turtledemo")
      shutil.copytree(sysconfig.get_path("stdlib"), lib, ignore=skip, ignore_dangling_symlinks=True)
    }
  }
}
)");
    write("pybuild/jolt.build", R"(task pybuild {
  use rule.pybuild
  export toolchain {
    kind   = "python"
    python = "install/bin/python3"
  }
}
)");
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["greeting.txt"]
    run     = python {
      import sys, hello
      (out / "greeting.txt").write_text(hello.GREETING + " " + str(sys.base_prefix.endswith("/install")))
    }
  }
  export gen { files = outputs(".txt") }
}
)");
    auto r = run({"gen@linux-amd64-embed"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("succeeded pyembed@linux-amd64-embed python.venv"), 1u) << printed;
    EXPECT_EQ(greeting("linux-amd64-embed"), "hello 1.0 True");
}

TEST_F(PythonToolchainTest, PYTHON001_S10_ADependencyOfAWheelThatThePackagesFileDoesntListFailsTheJob) {
    package("requests", "2.32.3", {"charset-normalizer<4,>=2", "idna<4,>=2.5", "PySocks!=1.5.7,>=1.5.6; extra == \"socks\""});
    lock("rules/requirements.lock", {{"hello", "1.0"}, {"requests", "2.32.3"}});
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("requests 2.32.3"), std::string("charset-normalizer"), std::string("rules/requirements.lock")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(PythonToolchainTest, PYTHON001_S11_TheIndexComesFromPipIndexUrlHttpsOnly) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed << logs();
    // Another https index: the python.wheels job's fingerprint covers it.
    for (const auto& [path, body] : std::map<std::string, std::string>(served)) {
        if (path.starts_with("/simple/")) served["/other" + path] = body;
    }
    index = server->URL.str() + "/other/simple";
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded py@linux-amd64 python.wheels"), 1u) << printed;
    EXPECT_EQ(requests().front(), "/other/simple/hello/");

    // An http index fails the job without fetching anything.
    index = "http://index.example/simple";
    r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("PIP_INDEX_URL"), std::string("http://index.example/simple")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_TRUE(requests().empty());
}

TEST_F(PythonToolchainTest, PYTHON001_S12_TheMachinesSitePackagesAreNotVisible) {
    // Only the environment's site-packages is on sys.path; a package of the
    // machine's site-packages or dist-packages, if it has one, isn't
    // importable.
    auto machine = python("import site, sys; site.main(); "
                          "import pkgutil; dirs=[p for p in sys.path if p.endswith(('site-packages','dist-packages'))]; "
                          "names=sorted(m.name for m in pkgutil.iter_modules(dirs) if m.name.isidentifier() and not m.name.startswith('_')); "
                          "print(names[0] if names else '')");
    write("rules/gen.rules", std::format(R"(rule gen {{
  job {{
    outputs = ["greeting.txt"]
    run     = python {{
      import importlib.util, sys
      outside = [p for p in sys.path if ("site-packages" in p or "dist-packages" in p) and not p.startswith(sys.prefix)]
      assert not outside, outside
      assert sys.prefix != sys.base_prefix, (sys.prefix, sys.base_prefix)
      machine = "{}"
      if machine:
        assert importlib.util.find_spec(machine) is None, machine
      (out / "greeting.txt").write_text("isolated")
    }}
  }}
  export gen {{ files = outputs(".txt") }}
}}
)",
                                         machine.value_or("")));
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(greeting(), "isolated");
}

TEST_F(PythonToolchainTest, PYTHON001_S13_APythonToolchainInAConfigurationWithAnImageRootIsAnEvaluationError) {
    write("jolt.workspace", ReadFile(Join(ws, "jolt.workspace")) + R"(config linux-amd64-img {
  os        = "linux"
  arch      = "amd64"
  root      = task py.env
  toolchain = ["gcc", "py"]
}
)");
    auto r = run({"gen@linux-amd64-img"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"linux-amd64-img\""), std::string("\"py\""), std::string("image's python3")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

namespace {

// rule.pytest on the workspace of PYTHON-002's background: calc/calc.py,
// calc/tests/test_add.py with test_one and test_two, and
// calc/tests/test_div.py with test_zero, which reads
// calc/tests/data/cases.json; the toolchain py's packages are pytest's.
class PytestTest : public PythonToolchainTest {
protected:
    std::string pytestWheels;

    void SetUp() override {
        PythonToolchainTest::SetUp();
        if (IsSkipped()) return;
        pytestWheels = std::string(gopp::os::Getenv("JOLT_TEST_PYTHON_PYTEST").view());
        if (pytestWheels.empty()) GTEST_SKIP() << "JOLT_TEST_PYTHON_PYTEST isn't set: run the tests in nix-shell (shell.nix)";
        std::vector<std::pair<std::string, std::string>> pins;
        for (const auto& rel : WalkTree(pytestWheels)) {
            if (!rel.ends_with(".whl")) continue;
            std::string name = rel.substr(0, rel.find('-'));
            std::string v = rel.substr(name.size() + 1);
            v = v.substr(0, v.find('-'));
            wheels[rel] = ReadFile(Join(pytestWheels, rel));
            serve(name, rel, wheels[rel]);
            pins.emplace_back(name, v);
        }
        ASSERT_FALSE(pins.empty()) << pytestWheels;
        std::string text;
        for (const auto& [name, v] : pins) {
            text += std::format("{}=={} --hash=sha256:{}\n", name, v, sha256(wheels.at(std::format("{}-{}-py3-none-any.whl", name, v))));
        }
        write("rules/requirements.lock", text);
        write("calc/calc.py", "def add(a, b):\n    return a + b\n\n\ndef div(a, b):\n    return a / b\n");
        write("calc/tests/test_add.py", "from calc import add\n\n\ndef test_one():\n    assert add(1, 0) == 1\n\n\ndef test_two():\n    assert add(1, 1) == 2\n");
        testZero("assert div(cases[\"a\"], cases[\"b\"]) == 2");
        write("calc/tests/data/cases.json", "{\"a\": 4, \"b\": 2}\n");
        task("data     = [\"tests/data/cases.json\"]\n");
    }
    void testZero(const std::string& check) {
        write("calc/tests/test_div.py", "import json\nimport pathlib\n\nfrom calc import div\n\n\ndef test_zero():\n"
                                        "    cases = json.loads((pathlib.Path(__file__).parent / \"data\" / \"cases.json\").read_text())\n    " +
                                            check + "\n");
    }
    void task(const std::string& more) {
        write("calc/jolt.build", "task calc.test {\n  param parallel: bool = false\n  param filter: string = \"\"\n  use rule.pytest {\n"
                                 "    sources  = glob(\"**/*.py\")\n    parallel = parallel\n    filter   = filter\n    " +
                                     more + "  }\n}\n");
    }
    std::string report(const std::string& out = "calc.test") const {
        std::string p = Join(ws, ".jolt/out/linux-amd64", out, "report/calc.test.xml");
        return IsRegular(p) ? ReadFile(p) : std::string("(no ") + p + ")";
    }
    static bool has(const std::string& text, const std::string& s) { return text.find(s) != std::string::npos; }
};

}  // namespace

TEST_F(PytestTest, PYTHON002_S01_WithoutParallelOneJobRunsEveryTest) {
    auto r = run({"calc.test@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("succeeded calc.test@linux-amd64 pytest.test"), 1u) << printed;
    EXPECT_EQ(count("pytest.list"), 0u) << printed;
    // With -p no:cacheprovider, in calc, with the environment of py.
    EXPECT_TRUE(has(logs(), "no:cacheprovider")) << logs();
    const std::string xml = report();
    for (const char* t : {"test_one", "test_two", "test_zero"}) EXPECT_TRUE(has(xml, std::format("name=\"{}\"", t))) << t << "\n" << xml;
}

TEST_F(PytestTest, PYTHON002_S02_WithParallelAListingJobCreatesOneJobPerTestFile) {
    auto r = run({"calc.test:parallel=true@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("succeeded calc.test:parallel=true@linux-amd64 pytest.list"), 1u) << printed;
    EXPECT_EQ(count("succeeded calc.test:parallel=true@linux-amd64 pytest.test tests/test_add.py"), 1u) << printed;
    EXPECT_EQ(count("succeeded calc.test:parallel=true@linux-amd64 pytest.test tests/test_div.py"), 1u) << printed;
    const std::string xml = report("calc.test+parallel=true");
    for (const char* t : {"test_one", "test_two", "test_zero"}) EXPECT_TRUE(has(xml, std::format("name=\"{}\"", t))) << t << "\n" << xml;
}

TEST_F(PytestTest, PYTHON002_S03_AFailedTestFailsTheBuildAndIsNamed) {
    testZero("assert div(cases[\"a\"], cases[\"b\"]) == 3");
    auto r = run({"calc.test:parallel=true@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("failed calc.test:parallel=true@linux-amd64 pytest.test tests/test_div.py"), 1u) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("calc.test"), std::string("tests/test_div.py"), std::string("tests/test_div.py::test_zero")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(PytestTest, PYTHON002_S04_RepeatingAFailedBuildRunsOnlyTheFailedFileAgain) {
    testZero("assert div(cases[\"a\"], cases[\"b\"]) == 3");
    ASSERT_EQ(run({"calc.test:parallel=true@linux-amd64"}).exit_code, 1) << printed;
    auto r = run({"calc.test:parallel=true@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("pytest.test tests/test_add.py ("), 0u) << printed;
    EXPECT_EQ(count("failed calc.test:parallel=true@linux-amd64 pytest.test tests/test_div.py"), 1u) << printed;
}

TEST_F(PytestTest, PYTHON002_S05_AConfigurationWithoutAPythonToolchainCantRunPytest) {
    auto r = run({"calc.test@linux-amd64-plain"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"calc.test\""), std::string("rule.pytest"), std::string("\"linux-amd64-plain\"")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(PytestTest, PYTHON002_S06_APythonToolchainWithoutPytestIsAnEvaluationError) {
    lock("rules/requirements.lock", {{"hello", "1.0"}});
    auto r = run({"calc.test@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"calc.test\""), std::string("\"py\""), std::string("don't include pytest")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(PytestTest, PYTHON002_S07_ATestThatReadsAnUndeclaredFileFailsItsJob) {
    audit = true;
    task("data     = []\n");
    auto r = run({"calc.test@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("calc/tests/data/cases.json"), std::string("read")}) EXPECT_TRUE(has(e, s)) << s << "\n" << e;
}

TEST_F(PytestTest, PYTHON002_S08_PytestWritesNothingIntoTheWorkspace) {
    auto r = run({"calc.test@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    for (const auto& rel : WalkTree(Join(ws, "calc"))) {
        EXPECT_FALSE(has(rel, ".pytest_cache")) << rel;
        EXPECT_FALSE(has(rel, "__pycache__")) << rel;
    }
}

TEST_F(PytestTest, PYTHON002_S09_AFilterForwardedFromTheCommandLineSelectsTests) {
    auto r = run({"calc.test:filter='one'@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    const std::string xml = report("calc.test+filter=one");
    EXPECT_TRUE(has(xml, "name=\"test_one\"")) << xml;
    EXPECT_FALSE(has(xml, "name=\"test_two\"")) << xml;
    EXPECT_FALSE(has(xml, "name=\"test_zero\"")) << xml;
}

TEST_F(PytestTest, PYTHON002_S10_NoCollectedTestIsNotAFailure) {
    task("data     = [\"tests/data/cases.json\"]\n    markers  = \"slow\"\n");
    auto r = run({"calc.test@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_FALSE(has(report(), "<testcase")) << report();
}

// ---- DSL-031: the jobs a for each over outputs("<dir>/<pattern>") creates
// get the python toolchain as declared jobs do (the user's decision of
// 2026-12-19): its interpreter, and its environment's packages, whose
// python.venv job is declared once a created job reads it, when no
// declared job does.

namespace {

// The rule greet: a listing job, which runs no python, writes one file per
// line of the listing into names/, and a python job per file imports hello
// and writes <stem>.greeting with its greeting and the file's text.
const char* greetRule = R"(rule greet {
  param listing: path
  use host.jolttest

  job {
    inputs  = [listing]
    outputs = ["names/"]
    run     = ["${host.jolttest}", "__jolt-test", "split", listing, "${out}/names"]
  }
  for each f in outputs("names/*.txt") {
    job {
      inputs  = [f]
      outputs = ["${f.stem}.greeting"]
      run     = python {
        import sys, hello
        f = inputs[0]
        (out / (f.stem + ".greeting")).write_text(hello.GREETING + " " + f.read_text().strip() + " " + str(sys.base_prefix.endswith("/install")))
      }
    }
  }
  export greetings { files = outputs(".greeting") }
}
)";

}  // namespace

TEST_F(PythonToolchainTest, DSL031_CreatedPythonJobsImportAPackageOfThePythonToolchain) {
    jolt::testing::HelperOnPath();  // host jolttest
    write("rules/hosts.rules", "host jolttest\n");
    write("rules/greet.rules", greetRule);
    write("names/jolt.build", "task names {\n  use rule.greet {\n    listing = \"names.list\"\n  }\n}\n");
    write("names/names.list", "ada=a\nbob=b\n");
    auto r = run({"names"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("succeeded py@linux-amd64 python.venv"), 1u) << printed;
    const std::string dir = Join(ws, ".jolt/out/linux-amd64/names/greetings");
    EXPECT_EQ(ReadFile(Join(dir, "ada.greeting")), "hello 1.0 a False") << printed;
    EXPECT_EQ(ReadFile(Join(dir, "bob.greeting")), "hello 1.0 b False") << printed;
    // The other configuration's packages, for the same files.
    r = run({"names@linux-amd64-old"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-old/names/greetings/ada.greeting")), "hello 0.9 a False") << printed;
}

TEST_F(PythonToolchainTest, DSL031_CreatedPythonJobsRunTheInterpreterATaskProvides) {
    if (auto why = interpreterCantBeCopied()) GTEST_SKIP() << *why;
    // As PYTHON001_S09: the environment names the interpreter where the
    // python.venv job saw it.
    if (base.starts_with("/jolt/")) GTEST_SKIP() << "the jobs' directories aren't at their fixed paths below " << base;
    jolt::testing::HelperOnPath();  // host jolttest
    write("rules/hosts.rules", "host jolttest\n");
    write("jolt.workspace", ReadFile(Join(ws, "jolt.workspace")) + R"(config linux-amd64-embed {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "pyembed"]
}
)");
    toolchains(minor, "toolchain pyembed : python {\n  task     = pybuild\n  packages = \"requirements.lock\"\n}\n");
    write("rules/pybuild.rules", R"(rule pybuild {
  job {
    outputs = ["install/"]
    run     = python {
      import os, shutil, sys, sysconfig
      inst = out / "install"
      (inst / "bin").mkdir(parents=True)
      shutil.copyfile(os.path.realpath(sys.executable), inst / "bin" / "python3")
      os.chmod(inst / "bin" / "python3", 0o755)
      lib = inst / "lib" / ("python%d.%d" % sys.version_info[:2])
      skip = shutil.ignore_patterns("site-packages", "dist-packages", "__pycache__", "test", "tests", "idlelib", "tkinter", "turtledemo")
      shutil.copytree(sysconfig.get_path("stdlib"), lib, ignore=skip, ignore_dangling_symlinks=True)
    }
  }
}
)");
    write("pybuild/jolt.build", "task pybuild {\n  use rule.pybuild\n  export toolchain {\n    kind   = \"python\"\n    python = \"install/bin/python3\"\n  }\n}\n");
    write("rules/greet.rules", greetRule);
    write("names/jolt.build", "task names {\n  use rule.greet {\n    listing = \"names.list\"\n  }\n}\n");
    write("names/names.list", "ada=a\n");
    auto r = run({"names@linux-amd64-embed"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(count("succeeded pyembed@linux-amd64-embed python.venv"), 1u) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-embed/names/greetings/ada.greeting")), "hello 1.0 a True") << printed;
}
