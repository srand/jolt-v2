// End-to-end tests of rule.mkdocs (DOCS-001) and rule.doxygen (DOCS-002)
// through the build session on real workspaces.
//
// rule.mkdocs runs MkDocs from a python toolchain whose packages pin it:
// the test program serves the wheels of MkDocs and what it requires from
// its package index (HTTPS with a test certificate, through a transport
// that trusts it), as the tests of rule.pytest do; shell.nix fetches them
// and names them in JOLT_TEST_PYTHON_MKDOCS. rule.doxygen runs the
// machine's doxygen, and dot for graphs, which nix-shell provides. Without
// them, the tests that need them skip with a message naming them.
#include "engine/session.hpp"
#include "python/packages.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <algorithm>
#include <format>
#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string sha256(std::string_view data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string out;
    for (auto b : sum) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

std::string errors(const SessionResult& r) {
    std::string s;
    for (const auto& e : r.errors) s += e + "\n";
    return s;
}

bool has(const std::string& text, const std::string& s) { return text.find(s) != std::string::npos; }

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    if (v.segments.empty()) return v.text;
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

// The jobs of a kind that a task instance declares.
std::vector<const jolt::dsl::DeclaredJob*> jobsOf(const SessionResult& r, const std::string& instance, const std::string& kind) {
    std::vector<const jolt::dsl::DeclaredJob*> out;
    for (const auto& i : r.instances) {
        if (i.name != instance) continue;
        for (const auto& j : i.jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
    }
    return out;
}

// The job of the build that ran a job of the kind: its name is the task
// instance's followed by the kind.
const JobInfo* ranJob(const SessionResult& r, const std::string& kind) {
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name.find("@linux-amd64 " + kind) != std::string::npos) return &j;
    }
    return nullptr;
}

// The files below a directory with their contents, by relative path.
std::map<std::string, std::string> tree(const std::string& dir) {
    std::map<std::string, std::string> out;
    for (const auto& rel : WalkTree(dir)) {
        if (IsRegular(Join(dir, rel))) out[rel] = ReadFile(Join(dir, rel));
    }
    return out;
}

// What python3 -I -S -c code prints, or nothing.
std::optional<std::string> python(const std::string& code) {
    auto exe = OnPath("python3");
    if (!exe) return std::nullopt;
    auto [out, err] = gopp::os::exec::Command(*exe, "-I", "-S", "-c", code)->Output();
    if (err) return std::nullopt;
    std::string s(gopp::asStringView(out));
    while (!s.empty() && s.back() == '\n') s.pop_back();
    return s;
}

// A common base: a workspace in the test's own directory below
// ~/.cache/jolt-tests, the session's printed text, and the test program
// on PATH as jtcopy, which a rule copies files with.
class DocsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void start(const std::string& prefix) {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    prefix + "-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        MkdirAll(Join(base, "bin"));
        Symlink(HelperProgram(), Join(base, "bin/jtcopy"));
        savedPath = gopp::os::Getenv("PATH").view();
        gopp::os::Setenv("PATH", Join(base, "bin") + jolt::testing::PathSep + savedPath);
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The workspace moved to another absolute path, with its own empty
    // cache, as on another machine: what it builds there runs again.
    void relocate() {
        MakeTreeWritable(ws);
        RemoveAll(Join(ws, ".jolt"));
        const std::string to = Join(base, "elsewhere", "a", "longer", "path", "ws");
        MkdirAll(Join(base, "elsewhere", "a", "longer", "path"));
        ASSERT_EQ(gopp::os::Rename(ws, to), nullptr);
        ws = to;
        cache = Join(base, "cache-elsewhere");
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

// ---- rule.mkdocs (DOCS-001)

// DOCS-001's Background: the configuration linux-amd64 names the python
// toolchain py312 (of the machine's python3's version), whose packages
// file pins MkDocs and what it requires; site/mkdocs.yml names the site
// Acme and the pages index.md and guide.md of site/docs.
class MkdocsTest : public DocsTest {
protected:
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::map<std::string, std::string> served;  // by path; others are 404
    // MkDocs's wheels: by normalized package name, its version and files.
    struct Package {
        std::string name, version;
        std::vector<std::string> files;
    };
    std::map<std::string, Package> packages;
    std::map<std::string, std::string> wheels;  // by file name

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto v = python("import platform; print(platform.python_version())");
        if (!v) GTEST_SKIP() << "no python3 on PATH: rule.mkdocs isn't tested (DOCS-001)";
        const std::string minor = v->substr(0, v->find('.', v->find('.') + 1));
        const std::string dir(gopp::os::Getenv("JOLT_TEST_PYTHON_MKDOCS").view());
        if (dir.empty()) GTEST_SKIP() << "JOLT_TEST_PYTHON_MKDOCS isn't set: run the tests in nix-shell (shell.nix)";
        // MarkupSafe and PyYAML are built for an interpreter's version.
        const std::string cp = "cp" + minor.substr(0, 1) + minor.substr(2);
        bool built = false;
        for (const auto& rel : WalkTree(dir)) built = built || (rel.starts_with("markupsafe-") && has(rel, "-" + cp + "-"));
        if (!built) GTEST_SKIP() << "JOLT_TEST_PYTHON_MKDOCS has no MarkupSafe wheel for python " << minor;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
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
        start("mkdocs");
        for (const auto& rel : WalkTree(dir)) {
            if (!rel.ends_with(".whl")) continue;
            auto parsed = jolt::python::ParseWheelName(rel);
            ASSERT_TRUE(parsed.has_value()) << rel;
            Package& p = packages[parsed->name];
            p.name = parsed->name;
            p.version = parsed->version;
            p.files.push_back(rel);
            wheels[rel] = ReadFile(Join(dir, rel));
        }
        ASSERT_TRUE(packages.contains("mkdocs")) << dir;
        for (const auto& [name, p] : packages) {
            std::string page = "<!DOCTYPE html><html><body>\n";
            for (const auto& f : p.files) {
                served["/files/" + f] = wheels.at(f);
                page += std::format("<a href=\"/files/{}#sha256={}\">{}</a><br/>\n", f, sha256(wheels.at(f)), f);
            }
            served["/simple/" + name + "/"] = page + "</body></html>\n";
        }
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "py312"]
}
config linux-amd64-plain {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("rules/toolchains.rules", std::format("toolchain py312 : python {{\n  version  = \"{}\"\n  packages = \"requirements.lock\"\n}}\n", minor));
        lock();
        // api.ref's artifact md, a page another job writes (S07).
        write("rules/api.rules", R"(host jtcopy

rule apiref {
  param src: path
  use host.jtcopy
  job {
    inputs  = [src]
    outputs = ["api.md"]
    run     = ["${host.jtcopy}", "__jolt-test", "copy", src, "${out}/api.md"]
  }
  export md {
    file: path = outputs("api.md")[0]
  }
}
)");
        write("api/jolt.build", "task api.ref {\n  use rule.apiref { src = \"api.md\" }\n}\n");
        write("api/api.md", "# API\n\nThe functions of Acme.\n");
        write("site/mkdocs.yml", "site_name: Acme\nsite_url: https://acme.example/\nnav:\n  - index.md\n  - guide.md\n");
        write("site/docs/index.md", "# Acme\n\nSee the [guide](guide.md).\n");
        write("site/docs/guide.md", "# Guide\n\nHow to use Acme.\n");
        write("site/jolt.build", "task site {\n  use rule.mkdocs\n}\n");
    }
    void TearDown() override {
        if (server) server->Close();
        DocsTest::TearDown();
    }
    // The packages file: every package's version, with the hash of each of
    // its wheels; without the packages named in without.
    void lock(const std::vector<std::string>& without = {}) {
        std::string text = "# pinned by their hashes\n";
        for (const auto& [name, p] : packages) {
            if (std::find(without.begin(), without.end(), name) != without.end()) continue;
            text += std::format("{}=={}", name, p.version);
            for (const auto& f : p.files) text += " \\\n    --hash=sha256:" + sha256(wheels.at(f));
            text += "\n";
        }
        write("rules/requirements.lock", text);
    }
    SessionResult run(std::vector<std::string> requests, bool force = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.force = force;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.pip_index_url = server->URL.str() + "/simple";
        return RunSession(o);
    }
    // The site: the artifact html, at .jolt/out/linux-amd64/<task>/html/
    // (rule 6).
    std::string html(const std::string& task = "site") const { return Join(ws, ".jolt/out/linux-amd64", task, "html"); }
};

}  // namespace

TEST_F(MkdocsTest, DOCS001_S01_TheSiteIsBuiltIntoTheHtmlArtifact) {
    auto r = run({"site@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    // One mkdocs.build job runs MkDocs's build strictly with py312's
    // interpreter and environment.
    auto jobs = jobsOf(r, "site@linux-amd64", "mkdocs.build");
    ASSERT_EQ(jobs.size(), 1u);
    std::string cmd;
    for (const auto& a : jobs[0]->run) cmd += plain(a) + " ";
    EXPECT_TRUE(has(cmd, "${toolchain.python} ")) << cmd;
    EXPECT_TRUE(has(cmd, " build --strict --config-file site/mkdocs.yml --site-dir ${out}/html")) << cmd;
    EXPECT_TRUE(jobs[0]->fields.contains(jolt::python::EnvField));
    EXPECT_EQ(count("succeeded site@linux-amd64 mkdocs.build"), 1u) << printed;
    EXPECT_EQ(count("succeeded py312@linux-amd64 python.venv"), 1u) << printed;
    EXPECT_TRUE(IsRegular(Join(html(), "index.html"))) << printed;
    EXPECT_TRUE(IsRegular(Join(html(), "guide/index.html"))) << printed;
    EXPECT_TRUE(has(ReadFile(Join(html(), "index.html")), "Acme"));
    // MkDocs wrote nothing into the workspace.
    EXPECT_FALSE(Exists(Join(ws, "site/site")));
}

TEST_F(MkdocsTest, DOCS001_S02_ABrokenLinkFailsTheBuild) {
    write("site/docs/guide.md", "# Guide\n\nSee [the missing page](missing.md).\n");
    auto r = run({"site@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("failed site@linux-amd64 mkdocs.build"), 1u) << printed;
    // Its line is followed by MkDocs's warning.
    const std::size_t line = printed.find("failed site@linux-amd64 mkdocs.build");
    ASSERT_NE(line, std::string::npos);
    const std::string after = printed.substr(line);
    EXPECT_TRUE(has(after, "guide.md")) << printed;
    EXPECT_TRUE(has(after, "missing.md")) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("site"), std::string("guide.md"), std::string("missing.md")}) EXPECT_TRUE(has(e, s)) << s << "\n" << e;
}

TEST_F(MkdocsTest, DOCS001_S03_AnUnchangedSiteIsFoundInTheCacheAndAnEditedPageBuildsItAgain) {
    ASSERT_EQ(run({"site@linux-amd64"}).exit_code, 0) << printed << logs();
    // Unchanged: the cache has it.
    auto again = run({"site@linux-amd64"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(count("mkdocs.build ("), 0u) << printed;
    write("site/docs/guide.md", "# Guide\n\nHow to use Acme, edited.\n");
    auto r = run({"site@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded site@linux-amd64 mkdocs.build"), 1u) << printed;
    EXPECT_TRUE(has(ReadFile(Join(html(), "guide/index.html")), "edited"));
    // So does a change of the packages file (rule 7).
    write("rules/requirements.lock", ReadFile(Join(ws, "rules/requirements.lock")) + "# changed\n");
    auto changed = run({"site@linux-amd64"});
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << printed;
    EXPECT_EQ(count("succeeded site@linux-amd64 mkdocs.build"), 1u) << printed;
}

TEST_F(MkdocsTest, DOCS001_S04_TheSiteIsTheSameOnEveryRun) {
    ASSERT_EQ(run({"site@linux-amd64"}).exit_code, 0) << printed << logs();
    const auto saved = tree(html());
    ASSERT_TRUE(saved.contains("sitemap.xml"));
    auto r = run({"site@linux-amd64"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded site@linux-amd64 mkdocs.build"), 1u) << printed;
    const auto now = tree(html());
    ASSERT_EQ(now.size(), saved.size());
    for (const auto& [rel, bytes] : saved) {
        ASSERT_TRUE(now.contains(rel)) << rel;
        EXPECT_TRUE(now.at(rel) == bytes) << rel << " differs";
    }
    // The sitemap dates every page 1970-01-01.
    const std::string sitemap = saved.at("sitemap.xml");
    std::size_t pages = 0;
    for (std::size_t at = sitemap.find("<lastmod>"); at != std::string::npos; at = sitemap.find("<lastmod>", at + 1)) {
        ++pages;
        EXPECT_EQ(sitemap.substr(at, 19), "<lastmod>1970-01-01") << sitemap;
    }
    EXPECT_EQ(pages, 2u) << sitemap;
}

TEST_F(MkdocsTest, DOCS001_S05_APythonToolchainWithoutMkdocsIsAnEvaluationError) {
    lock({"mkdocs"});
    auto r = run({"site@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"site\""), std::string("site/jolt.build:1:"), std::string("\"py312\""),
                                 std::string("don't include mkdocs")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
    EXPECT_EQ(count("mkdocs.build ("), 0u) << printed;
}

TEST_F(MkdocsTest, DOCS001_AConfigurationWithoutAPythonToolchainCantRunMkdocs) {
    auto r = run({"site@linux-amd64-plain"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"site\""), std::string("site/jolt.build:1:"), std::string("rule.mkdocs"),
                                 std::string("\"linux-amd64-plain\"")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(MkdocsTest, DOCS001_AMissingConfigOrDocsIsAnEvaluationError) {
    write("site/jolt.build", "task site {\n  use rule.mkdocs { config = \"other.yml\" }\n}\n");
    auto r = run({"site@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"site\""), std::string("site/jolt.build:2:"), std::string("site/other.yml"), std::string("doesn't exist")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
    write("site/jolt.build", "task site {\n  use rule.mkdocs { docs = \"docs/index.md\" }\n}\n");
    r = run({"site@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    e = errors(r);
    for (const std::string& s : {std::string("\"site\""), std::string("site/jolt.build:2:"), std::string("site/docs/index.md"),
                                 std::string("isn't a directory")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(MkdocsTest, DOCS001_S06_AnUndeclaredFileFailsTheBuild) {
    write("site/mkdocs.yml", "site_name: Acme\ntheme:\n  name: mkdocs\n  custom_dir: overrides\nnav:\n  - index.md\n  - guide.md\n");
    write("site/overrides/main.html", "{% extends \"base.html\" %}\n");
    auto r = run({"site@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("failed site@linux-amd64 mkdocs.build"), 1u) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "site/overrides")) << e;
    // Declared in data, it builds.
    write("site/jolt.build", "task site {\n  use rule.mkdocs { data = glob(\"overrides/**\") }\n}\n");
    auto ok = run({"site@linux-amd64"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok) << printed;
}

TEST_F(MkdocsTest, DOCS001_S07_ADocumentationDirectoryThatAJobAssemblesIsBuilt) {
    write("site/jolt.build", R"(task site.full {
  requires = [api.ref]
  d = use rule.tree {
    files = {
      "index.md" = "docs/index.md",
      "guide.md" = "docs/guide.md",
      "api.md" = api.ref.md.file,
    }
  }
  use rule.mkdocs { docs = d.dir }
}
)");
    auto r = run({"site.full@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    const JobInfo* t = ranJob(r, "tree");
    const JobInfo* m = ranJob(r, "mkdocs.build");
    ASSERT_TRUE(t && m) << printed;
    EXPECT_LT(t->finished, m->started);
    EXPECT_TRUE(IsRegular(Join(html("site.full"), "api/index.html"))) << printed;
    EXPECT_TRUE(IsRegular(Join(html("site.full"), "guide/index.html"))) << printed;
}

TEST_F(MkdocsTest, DOCS001_S08_TheSiteIsPackedByALaterUseLine) {
    write("site/jolt.build", R"(task site.pack {
  s = use rule.mkdocs
  use rule.archive {
    dir    = s.html
    format = "tar.gz"
  }
}
)");
    auto r = run({"site.pack@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    const JobInfo* m = ranJob(r, "mkdocs.build");
    const JobInfo* a = ranJob(r, "archive");
    ASSERT_TRUE(m && a) << printed;
    EXPECT_LT(m->finished, a->started);
    const std::string archive = Join(ws, ".jolt/out/linux-amd64/site.pack/dist/site.pack.tar.gz");
    ASSERT_TRUE(IsRegular(archive)) << printed;
    // It holds the site's pages.
    auto [zr, zerr] = gopp::gzip::NewReader(gopp::bytes::NewBufferString(ReadFile(archive)));
    ASSERT_FALSE(zerr);
    auto [plainTar, rerr] = gopp::io::ReadAll(*zr);
    ASSERT_FALSE(rerr);
    auto tr = gopp::tar::NewReader(gopp::bytes::NewBufferString(std::string(gopp::asStringView(plainTar))));
    std::vector<std::string> names;
    for (;;) {
        auto [h, err] = tr->Next();
        if (err) break;
        names.push_back(std::string(h.Name.view()));
    }
    EXPECT_TRUE(std::any_of(names.begin(), names.end(), [](const std::string& n) { return n.ends_with("index.html"); }));
    EXPECT_TRUE(std::any_of(names.begin(), names.end(), [](const std::string& n) { return n.ends_with("guide/index.html"); }));
}

// ---- rule.doxygen (DOCS-002)

namespace {

// DOCS-002's Background: lib/Doxyfile sets PROJECT_NAME and INPUT,
// lib/include/acme/parse.hpp documents parse, and lib.docs uses
// rule.doxygen on the headers.
class DoxygenTest : public DocsTest {
protected:
    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("doxygen")) GTEST_SKIP() << "no doxygen on PATH: rule.doxygen isn't tested (DOCS-002)";
        start("doxygen");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("lib/Doxyfile", "PROJECT_NAME = \"Acme\"\nINPUT = include\n");
        parse("@param text the text to parse");
        task({});
    }
    void parse(const std::string& params) {
        write("lib/include/acme/parse.hpp", "#pragma once\n\n/// @file\n/// Parsing.\n\nnamespace acme {\n\n/// Parses text.\n/// " + params +
                                               "\n/// @return the number of words\nint parse(const char* text);\n\n}  // namespace acme\n");
    }
    // lib/jolt.build: lib.docs's use block sets inputs and these values, in
    // canonical format (DSL-017), followed by the line more.
    void task(std::vector<std::pair<std::string, std::string>> values, const std::string& more = "") {
        values.insert(values.begin(), {"inputs", "glob(\"include/**/*.hpp\")"});
        std::size_t width = 0;
        for (const auto& [k, v] : values) width = std::max(width, k.size());
        std::string block;
        for (const auto& [k, v] : values) block += "    " + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
        if (!more.empty()) block += "    " + more + "\n";
        write("lib/jolt.build", "task lib.docs {\n  use rule.doxygen {\n" + block + "  }\n}\n");
    }
    // jolt build --audit (SANDBOX-011): a test that expects a sandbox
    // violation asks for an audit.
    std::optional<bool> audit;
    SessionResult run(std::vector<std::string> requests, bool force = false) {
        printed.clear();
        SessionOptions o;
        o.audit = audit;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.force = force;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    // A path in .jolt/out/linux-amd64-gcc/lib.docs/, where the artifacts
    // html and xml are (rule 7).
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc/lib.docs", rel); }
    // The configuration Jolt wrote for the task's doxygen job.
    static std::string config(const SessionResult& r) {
        auto jobs = jobsOf(r, "lib.docs@linux-amd64-gcc", "doxygen");
        if (jobs.size() != 1) return "(no doxygen job)";
        std::string s;
        for (const auto& [name, lines] : jobs[0]->files) {
            for (const auto& l : lines) s += plain(l) + "\n";
        }
        return s;
    }
};

}  // namespace

TEST_F(DoxygenTest, DOCS002_S01_TheApiPagesAreGeneratedIntoTheHtmlArtifact) {
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(jobsOf(r, "lib.docs@linux-amd64-gcc", "doxygen").size(), 1u);
    EXPECT_EQ(count("succeeded lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const std::string c = config(r);
    for (const std::string& s : {std::string("INPUT = \"lib/include/acme/parse.hpp\""), std::string("RECURSIVE = NO"), std::string("HTML_OUTPUT = html")}) {
        EXPECT_TRUE(has(c, s)) << s << "\n" << c;
    }
    EXPECT_TRUE(IsRegular(out("html/index.html"))) << printed;
    EXPECT_FALSE(Exists(out("xml"))) << printed;
    // The function is documented.
    bool documented = false;
    for (const auto& [rel, text] : tree(out("html"))) documented = documented || has(text, "Parses text.");
    EXPECT_TRUE(documented);
    // doxygen wrote nothing into the workspace.
    EXPECT_FALSE(Exists(Join(ws, "lib/html")));
}

TEST_F(DoxygenTest, DOCS002_S02_WarningsAreShownAndDontFailTheBuildByDefault) {
    parse("@param len its length");
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::size_t line = printed.find("succeeded lib.docs@linux-amd64-gcc doxygen");
    ASSERT_NE(line, std::string::npos) << printed;
    const std::string after = printed.substr(line);
    EXPECT_TRUE(has(after, "include/acme/parse.hpp")) << printed;
    EXPECT_TRUE(has(after, "len")) << printed;
    EXPECT_TRUE(has(after, "warning:")) << printed;
}

TEST_F(DoxygenTest, DOCS002_S03_WarningsAsErrorsFailsTheBuildOnAWarning) {
    // doxygen's one warning: without WARN_IF_INCOMPLETE_DOC, it doesn't also
    // warn that text isn't documented.
    write("lib/Doxyfile", "PROJECT_NAME = \"Acme\"\nINPUT = include\nWARN_IF_INCOMPLETE_DOC = NO\n");
    parse("@param len its length");
    task({{"warnings_as_errors", "true"}});
    auto r = run({"lib.docs"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_TRUE(has(config(r), "WARN_AS_ERROR = FAIL_ON_WARNINGS")) << config(r);
    EXPECT_EQ(count("failed lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("lib.docs"), std::string("1 warning,")}) EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    // Without the warning, it succeeds.
    parse("@param text the text to parse");
    auto ok = run({"lib.docs"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok) << printed;
}

TEST_F(DoxygenTest, DOCS002_S04_XmlOutputIsPublishedOnRequest) {
    task({{"xml", "true"}});
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("xml/index.xml"))) << printed;
    EXPECT_TRUE(IsRegular(out("html/index.html"))) << printed;
}

TEST_F(DoxygenTest, DOCS002_S05_ThePagesAreTheSameOnEveryRun) {
    ASSERT_EQ(run({"lib.docs"}).exit_code, 0) << printed;
    const auto saved = tree(out("html"));
    ASSERT_FALSE(saved.empty());
    auto r = run({"lib.docs"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const auto now = tree(out("html"));
    ASSERT_EQ(now.size(), saved.size());
    for (const auto& [rel, bytes] : saved) {
        ASSERT_TRUE(now.contains(rel)) << rel;
        EXPECT_TRUE(now.at(rel) == bytes) << rel << " differs";
        // No page holds a date or the workspace's absolute path.
        EXPECT_FALSE(has(bytes, ws)) << rel;
        EXPECT_FALSE(has(bytes, "Generated on")) << rel;
    }
}

TEST_F(DoxygenTest, DOCS002_S06_AnOverrideSetsADoxyfileTag) {
    ASSERT_EQ(run({"lib.docs"}).exit_code, 0) << printed;
    task({{"overrides", "{ PROJECT_NUMBER = \"1.2\" }"}});
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const std::string index = ReadFile(out("html/index.html"));
    EXPECT_TRUE(has(index, "Acme")) << index;
    EXPECT_TRUE(has(index, "1.2")) << index;
}

TEST_F(DoxygenTest, DOCS002_S07_OverridingATagThatJoltSetsIsAnEvaluationError) {
    task({{"overrides", "{ OUTPUT_DIRECTORY = \"out\" }"}});
    auto r = run({"lib.docs"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"lib.docs\""), std::string("OUTPUT_DIRECTORY"), std::string("lib/jolt.build:4:"),
                                 std::string("rule.doxygen sets it")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
    EXPECT_EQ(count("doxygen ("), 0u) << printed;
}

TEST_F(DoxygenTest, DOCS002_S08_AFileTheDoxyfileNamesButTheTaskDoesntDeclareFailsTheBuild) {
    audit = true;
    write("lib/Doxyfile", "PROJECT_NAME = \"Acme\"\nINPUT = include\nLAYOUT_FILE = layout.xml\n");
    write("lib/layout.xml", "<doxygenlayout version=\"1.0\"></doxygenlayout>\n");
    auto r = run({"lib.docs"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_EQ(count("failed lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "lib/layout.xml")) << e;
    // Declared in data, it builds.
    task({{"data", "[\"layout.xml\"]"}});
    auto ok = run({"lib.docs"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok) << printed;
}

TEST_F(DoxygenTest, DOCS002_InputsEmptyOrAMissingDoxyfileIsAnEvaluationError) {
    write("lib/jolt.build", "task lib.docs {\n  use rule.doxygen {\n    inputs = []\n  }\n}\n");
    auto r = run({"lib.docs"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"lib.docs\""), std::string("lib/jolt.build:3:"), std::string("is empty")}) EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    write("lib/jolt.build", "task lib.docs {\n  use rule.doxygen {\n    inputs   = glob(\"include/**/*.hpp\")\n    doxyfile = \"Missing\"\n  }\n}\n");
    r = run({"lib.docs"});
    EXPECT_NE(r.exit_code, 0);
    e = errors(r);
    for (const std::string& s : {std::string("\"lib.docs\""), std::string("lib/jolt.build:4:"), std::string("lib/Missing"), std::string("doesn't exist")}) {
        EXPECT_TRUE(has(e, s)) << s << "\n" << e;
    }
}

TEST_F(DoxygenTest, DOCS002_AWorkspaceMayDefineDoxygen) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/hosts.rules", "host doxygen\n");
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(DoxygenTest, DOCS002_AGrantedDotDrawsTheDoxyfilesGraphs) {
    if (!OnPath("dot")) GTEST_SKIP() << "no dot on PATH: rule.doxygen's graphs aren't tested (DOCS-002)";
    write("lib/Doxyfile", "PROJECT_NAME = \"Acme\"\nHAVE_DOT = YES\nDOT_IMAGE_FORMAT = svg\nEXTRACT_ALL = YES\n");
    write("lib/include/acme/shape.hpp", "#pragma once\nnamespace acme {\n/// A shape.\nstruct Shape {};\n/// A circle.\nstruct Circle : Shape {};\n}\n");
    // Without dot, HAVE_DOT is NO: no graph.
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has(config(r), "HAVE_DOT = NO"));
    auto graphs = [&] {
        std::size_t n = 0;
        for (const auto& [rel, text] : tree(out("html"))) n += rel.ends_with("__inherit__graph.svg") ? 1 : 0;
        return n;
    };
    EXPECT_EQ(graphs(), 0u);
    task({}, "use host.dot");
    r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has(config(r), "DOT_PATH = \"${host.dot}\"")) << config(r);
    EXPECT_GT(graphs(), 0u) << printed;
}

TEST_F(MkdocsTest, DOCS001_S04_TheSiteIsTheSameInAWorkspaceAtAnotherPath) {
    // Rule 5: byte-identical sites on every machine, where the workspace
    // and the cache are elsewhere.
    auto r = run({"site@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto saved = tree(html());
    ASSERT_FALSE(saved.empty());
    const std::string first = ws;
    relocate();
    ASSERT_FALSE(HasFatalFailure());
    r = run({"site@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded site@linux-amd64 mkdocs.build"), 1u) << printed;
    const auto now = tree(html());
    ASSERT_EQ(now.size(), saved.size());
    for (const auto& [rel, bytes] : saved) {
        ASSERT_TRUE(now.contains(rel)) << rel;
        EXPECT_TRUE(now.at(rel) == bytes) << rel << " differs";
        EXPECT_FALSE(has(bytes, first)) << rel;
        EXPECT_FALSE(has(now.at(rel), ws)) << rel;
    }
}

TEST_F(DoxygenTest, DOCS002_S05_ThePagesAreTheSameInAWorkspaceAtAnotherPath) {
    // Rule 6: byte-identical html and xml on every machine, where the
    // workspace and the cache are elsewhere.
    task({{"xml", "true"}});
    auto r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto both = [&] {
        auto t = tree(out("html"));
        for (auto& [rel, bytes] : tree(out("xml"))) t["xml/" + rel] = std::move(bytes);
        return t;
    };
    const auto saved = both();
    ASSERT_TRUE(saved.contains("index.html"));
    ASSERT_TRUE(saved.contains("xml/index.xml"));
    const std::string first = ws;
    relocate();
    ASSERT_FALSE(HasFatalFailure());
    r = run({"lib.docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count("succeeded lib.docs@linux-amd64-gcc doxygen"), 1u) << printed;
    const auto now = both();
    ASSERT_EQ(now.size(), saved.size());
    for (const auto& [rel, bytes] : saved) {
        ASSERT_TRUE(now.contains(rel)) << rel;
        EXPECT_TRUE(now.at(rel) == bytes) << rel << " differs";
        // No page holds either workspace's absolute path.
        EXPECT_FALSE(has(bytes, first)) << rel;
        EXPECT_FALSE(has(now.at(rel), ws)) << rel;
    }
}
