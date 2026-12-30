// End-to-end tests of remote includes (DSL-024): jolt.workspace lists
// include = [{ url = "https://...", sha256 = "..." }], and the recipes of
// the archive's workspace are part of the build. The archives are served by
// a local HTTPS server, through a transport that trusts its test
// certificate, as the tests of DOWNLOAD-001 serve theirs.
#include "download/compressed.hpp"
#include "download/download.hpp"
#include "engine/session.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

using namespace jolt::engine;
using jolt::dsl::DeclaredJob;
using namespace jolt::testing;
namespace tar = gopp::tar;

namespace {

std::string hexOf(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// An entry of a test archive: a file, or a link with its target.
struct Entry {
    std::string name;
    std::string content;
    char type = tar::TypeReg;
    std::string link = {};
};

// With a commit, starts it with git archive's global header.
std::string tarGz(const std::vector<Entry>& entries, const std::string& commit = "") {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    if (!commit.empty()) {
        tar::Header h;
        h.Name = "pax_global_header";
        h.Typeflag = tar::TypeXGlobalHeader;
        h.PAXRecords["comment"] = gopp::string(commit);
        EXPECT_FALSE(tw->WriteHeader(h));
    }
    for (const auto& e : entries) {
        tar::Header h;
        h.Name = gopp::string(e.name);
        h.Typeflag = e.type;
        h.Mode = e.type == tar::TypeReg ? 0644 : e.type == tar::TypeDir ? 0755 : 0777;
        h.Linkname = gopp::string(e.link);
        h.Size = e.type == tar::TypeReg ? static_cast<gopp::int64>(e.content.size()) : 0;
        EXPECT_FALSE(tw->WriteHeader(h));
        if (e.type == tar::TypeReg) {
            EXPECT_FALSE(gopp::io::WriteString(*tw, e.content).second);
        }
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// The rules of the archive's workspace: pkg.copy copies the task's src into
// its artifact pkg.
const char* pkgRules = R"(host jolttest

rule pkg.copy {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["pkg.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/pkg.txt"]
  }
  export pkg { files = outputs(".txt") }
}
)";

// The rules of the workspace root: app.copy copies the artifact pkg of the
// task it requires; root.copy is pkg.copy of the root's own.
const char* rootRules = R"(host jolttest

rule app.copy {
  use host.jolttest
  job {
    inputs  = deps.pkg.files
    outputs = ["app.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "copy"] + deps.pkg.files + ["${out}/app.txt"]
  }
  export out { files = outputs(".txt") }
}

rule root.copy {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["pkg.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/pkg.txt"]
  }
  export pkg { files = outputs(".txt") }
}
)";

class RemoteIncludeTest : public WorkspaceTest {
protected:
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::map<std::string, std::string> served;  // bodies by path; others are 404
    std::map<std::string, std::size_t> requests;
    std::string rev1;

    // The Background of DSL-024.feature: /pkgs/rev1.tar.gz holds one
    // top-level directory pkgs-rev1 with a jolt.workspace and task zlib, and
    // line 3 of jolt.workspace includes it; app requires zlib.
    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            std::string path = r.URL.Path.str();
            std::optional<std::string> body;
            {
                std::lock_guard lock(mu);
                ++requests[path];
                if (auto it = served.find(path); it != served.end()) body = it->second;
            }
            w.WriteHeader(body ? 200 : 404);
            if (body) gopp::io::WriteString(w, *body);
        }));
        makeWorkspace("remote-include-");
        rev1 = archive("pkgs-rev1", {});
        serve("/pkgs/rev1.tar.gz", rev1);
        rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(rev1)}});
        write("rules/app.rules", rootRules);
        write("app/jolt.build", "task app {\n  use rule.app.copy\n  requires = [zlib]\n}\n");
    }
    void TearDown() override {
        server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    std::string url(const std::string& path) const { return server->URL.str() + path; }
    void serve(const std::string& path, const std::string& body) {
        std::lock_guard lock(mu);
        served[path] = body;
    }
    std::size_t requestsFor(const std::string& path) {
        std::lock_guard lock(mu);
        return requests[path];
    }

    // The archive's workspace below top ("" for none): zlib and curl, which
    // requires zlib, with more entries, by their path below top, replacing
    // or adding to them (an empty content removes one).
    static std::string archive(const std::string& top, std::map<std::string, std::string> more, std::vector<Entry> extra = {},
                               const std::string& commit = "") {
        std::map<std::string, std::string> files = {
            {"jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n"},
            {"rules/pkg.rules", pkgRules},
            {"zlib/jolt.build", "task zlib {\n  use rule.pkg.copy { src = \"data.txt\" }\n}\n"},
            {"zlib/data.txt", "zlib\n"},
            {"curl/jolt.build", "task curl {\n  use rule.pkg.copy { src = \"data.txt\" }\n  requires = [zlib]\n}\n"},
            {"curl/data.txt", "curl\n"},
        };
        for (auto& [k, v] : more) {
            if (v.empty()) {
                files.erase(k);
            } else {
                files[k] = v;
            }
        }
        std::vector<Entry> entries;
        if (!top.empty()) entries.push_back(Entry{top + "/", "", tar::TypeDir});
        for (const auto& [k, v] : files) entries.push_back(Entry{top.empty() ? k : top + "/" + k, v});
        for (auto& e : extra) entries.push_back(std::move(e));
        return tarGz(entries, commit);
    }

    // jolt.workspace, with the remote includes (url, sha256) on line 3 and
    // more include entries after them.
    void rootWorkspace(const std::vector<std::pair<std::string, std::string>>& remotes, const std::vector<std::string>& dirs = {}) {
        std::string list;
        for (const auto& [u, h] : remotes) list += (list.empty() ? "" : ", ") + std::string("{ url = \"") + u + "\", sha256 = \"" + h + "\" }";
        for (const auto& d : dirs) list += (list.empty() ? "\"" : ", \"") + d + "\"";
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [" + list +
                                    "]\n  rules          = \"rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                                    "  toolchain = \"gcc\"\n}\n");
    }
    SessionResult session(std::vector<std::string> request, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(request);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};  // no retries
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> request) { return session(std::move(request), false); }
    SessionResult build(std::vector<std::string> request) { return session(std::move(request), true); }
    // Builds need the sandbox, the configuration's toolchain and the test
    // program as host jolttest.
    static std::optional<std::string> cantBuild() {
        if (auto why = jolt::sandbox::Unavailable()) return *why;
        if (!jolt::testing::OnPath("g++")) return std::string("no g++ for the configuration's toolchain");
        jolt::testing::HelperOnPath();
        return std::nullopt;
    }

    static std::string notes(const SessionResult& r) {
        std::string s;
        for (const auto& n : r.notes) s += n + "\n";
        return s;
    }
    static std::string args(const InstanceInfo* i) {
        std::string s;
        if (!i) return "(no instance)";
        for (const auto& j : i->jobs) {
            for (const auto& a : j.run) {
                for (const auto& seg : a.segments) s += seg.text;
                s += " ";
            }
        }
        return s;
    }
    // The names of the jobs whose commands ran.
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
    static bool ranTask(const SessionResult& r, const std::string& task) {
        for (const auto& n : ran(r)) {
            if (n.starts_with(task + "@")) return true;
        }
        return false;
    }
    std::string remoteRoot(const std::string& sha) const { return Join(ws, ".jolt/remote", sha); }
    // Every path below dir, relative to it, with a link's target.
    static std::set<std::string> listing(const std::string& dir) {
        std::set<std::string> out;
        for (std::string rel : WalkTree(dir)) {
            if (IsSymlink(Join(dir, rel))) rel += " -> " + Readlink(Join(dir, rel));
            out.insert(rel);
        }
        return out;
    }
};

}  // namespace

TEST_F(RemoteIncludeTest, DSL024_S01_ATaskRequiresATaskOfARemoteInclude) {
    auto e = evaluate({"app"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    // zlib's job is that of the archive's recipe, with its paths relative
    // to the archive's root.
    EXPECT_NE(args(instance(e, "zlib@linux-amd64-gcc")).find("copy .jolt/remote/" + hexOf(rev1) + "/zlib/data.txt"), std::string::npos) << args(instance(e, "zlib@linux-amd64-gcc"));
    EXPECT_TRUE(IsRegular(Join(remoteRoot(hexOf(rev1)), "jolt.workspace")));
    EXPECT_FALSE(Exists(Join(remoteRoot(hexOf(rev1)), "pkgs-rev1")));
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    RemoveAll(Join(ws, ".jolt"));
    RemoveAll(cache);
    std::size_t before = requestsFor("/pkgs/rev1.tar.gz");
    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsFor("/pkgs/rev1.tar.gz"), before + 1);
    EXPECT_TRUE(ranTask(r, "zlib"));
    EXPECT_TRUE(ranTask(r, "app"));
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/out/app.txt")), "zlib\n");
}

TEST_F(RemoteIncludeTest, DSL024_S02_ACachedArchiveIsUsedWithoutNetworkAccess) {
    ASSERT_EQ(evaluate({"app"}).exit_code, 0) << printed;
    ASSERT_EQ(requestsFor("/pkgs/rev1.tar.gz"), 1u);
    // No network: the server is gone, and a fresh checkout has no
    // unpacked archive, so it comes from the local cache.
    server->Close();
    RemoveAll(Join(ws, ".jolt"));
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(requestsFor("/pkgs/rev1.tar.gz"), 1u);
    EXPECT_TRUE(IsRegular(Join(remoteRoot(hexOf(rev1)), "zlib/jolt.build")));
    // And once unpacked, it is used as it is.
    auto again = evaluate({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto b = build({"app"});
    ASSERT_EQ(b.exit_code, 0) << errors(b) << printed;
    EXPECT_EQ(requestsFor("/pkgs/rev1.tar.gz"), 1u);
}

TEST_F(RemoteIncludeTest, DSL024_S03_AnArchiveWhoseHashDiffersIsAnError) {
    std::string other = archive("pkgs-rev1", {{"zlib/data.txt", "evil\n"}});
    serve("/pkgs/rev1.tar.gz", other);
    auto r = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(ran(r).empty());
    for (const std::string& s : {url("/pkgs/rev1.tar.gz"), hexOf(rev1), hexOf(other), std::string("jolt.workspace:3:")}) {
        EXPECT_NE(errors(r).find(s), std::string::npos) << s << " in " << errors(r);
    }
    // Nothing of it is loaded or kept.
    EXPECT_FALSE(Exists(remoteRoot(hexOf(rev1))));
    EXPECT_FALSE(Exists(remoteRoot(hexOf(other))));
    serve("/pkgs/rev1.tar.gz", rev1);
    ASSERT_EQ(evaluate({"app"}).exit_code, 0);
    EXPECT_EQ(requestsFor("/pkgs/rev1.tar.gz"), 2u);  // fetched again: the bad bytes weren't kept
}

TEST_F(RemoteIncludeTest, DSL024_S04_AUrlThatIsntHttpsIsAnError) {
    std::string plain = url("/pkgs/rev1.tar.gz");
    plain.replace(0, 5, "http");
    rootWorkspace({{plain, hexOf(rev1)}});
    auto r = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(ran(r).empty());
    EXPECT_NE(errors(r).find("jolt.workspace:3:"), std::string::npos) << errors(r);
    EXPECT_EQ(requestsFor("/pkgs/rev1.tar.gz"), 0u);
}

TEST_F(RemoteIncludeTest, DSL024_S05_AWorkspaceTaskReplacesARemoteIncludesTaskOfTheSameName) {
    write("zlib/jolt.build", "task zlib {\n  use rule.root.copy { src = \"root-data.txt\" }\n}\n");
    write("zlib/root-data.txt", "root zlib\n");
    auto r = evaluate({"curl"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // curl requires the workspace root's zlib.
    const InstanceInfo* curl = instance(r, "curl@linux-amd64-gcc");
    ASSERT_NE(curl, nullptr);
    EXPECT_EQ(curl->deps, std::vector<std::string>{"zlib@linux-amd64-gcc"});
    EXPECT_NE(args(instance(r, "zlib@linux-amd64-gcc")).find("copy zlib/root-data.txt"), std::string::npos) << args(instance(r, "zlib@linux-amd64-gcc"));
    // A note names both definitions.
    EXPECT_NE(notes(r).find("note: the task \"zlib\" at zlib/jolt.build line 1 replaces the task \"zlib\" of a remote include at zlib/jolt.build line 1 of " +
                            url("/pkgs/rev1.tar.gz")),
              std::string::npos)
        << notes(r);
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto b = build({"curl", "app"});
    ASSERT_EQ(b.exit_code, 0) << errors(b) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/out/app.txt")), "root zlib\n");
}

TEST_F(RemoteIncludeTest, DSL024_S06_AnArchiveEntryThatLeavesTheTreeIsAnError) {
    std::string evil = archive("pkgs-rev1", {}, {Entry{"../../etc/evil", "evil\n"}});
    serve("/pkgs/evil.tar.gz", evil);
    rootWorkspace({{url("/pkgs/evil.tar.gz"), hexOf(evil)}});
    auto r = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(ran(r).empty());
    for (const std::string& s : {url("/pkgs/evil.tar.gz"), std::string("\"../../etc/evil\"")}) {
        EXPECT_NE(errors(r).find(s), std::string::npos) << s << " in " << errors(r);
    }
    EXPECT_FALSE(Exists(remoteRoot(hexOf(evil))));
    EXPECT_FALSE(Exists(Join(ws, ".jolt/etc")));
    EXPECT_FALSE(Exists(Join(ws, "etc")));
    EXPECT_FALSE(Exists(Join(base, "etc")));
}

TEST_F(RemoteIncludeTest, DSL024_S07_ANewArchiveRebuildsOnlyWhatChanged) {
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto first = build({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    std::string rev2 = archive("pkgs-rev2", {{"curl/jolt.build", "# rev2\ntask curl {\n  use rule.pkg.copy { src = \"data.txt\" }\n  requires = [zlib]\n}\n"}});
    serve("/pkgs/rev2.tar.gz", rev2);
    rootWorkspace({{url("/pkgs/rev2.tar.gz"), hexOf(rev2)}});
    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsFor("/pkgs/rev2.tar.gz"), 1u);
    EXPECT_TRUE(ran(r).empty()) << printed;  // zlib and app are found in the cache
    for (const std::string& i : {std::string("zlib@linux-amd64-gcc"), std::string("app@linux-amd64-gcc")}) {
        ASSERT_NE(instance(r, i), nullptr) << i;
        EXPECT_EQ(instance(r, i)->fingerprints, instance(first, i)->fingerprints) << i;
    }
}

// A remote include's files are read whether or not they are in canonical
// format (DSL-017 rule 14): its rule that still says provides builds, and
// provides as with provide (DSL-008).
TEST_F(RemoteIncludeTest, DSL017_S12_ARemoteIncludeThatIsntInCanonicalFormatStillBuilds) {
    std::string rev = archive("pkgs-old", {{"rules/gen.rules", R"(rule pkg.step {
  param names: list<string> = []
  job {
    outputs = ["step.txt"]
    run     = ["step"] + names
  }
  provides names += ["step"]
}
)"},
                                           {"zlib/jolt.build", "task zlib {\n  use rule.pkg.step\n  use rule.pkg.step\n}\n"}});
    serve("/pkgs/old.tar.gz", rev);
    rootWorkspace({{url("/pkgs/old.tar.gz"), hexOf(rev)}});
    auto e = evaluate({"zlib"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    // The second use receives what the first provided.
    EXPECT_EQ(args(instance(e, "zlib@linux-amd64-gcc")), "step step step ") << args(instance(e, "zlib@linux-amd64-gcc"));
}

// ---- more of the rules of DSL-024

// S08: the same recipes as an xz-compressed tar archive; and, beyond the
// scenario, as each other compressed tar of DOWNLOAD-001's extensions.
TEST_F(RemoteIncludeTest, DSL024_S08_ARemoteIncludeMayBeAnXzCompressedTarArchive) {
    // rev1's tar, without its gzip.
    auto [zr, zerr] = gopp::gzip::NewReader(gopp::bytes::NewReader(gopp::toBytes(rev1)));
    ASSERT_FALSE(zerr);
    auto [tarBytes, rerr] = gopp::io::ReadAll(*zr);
    ASSERT_FALSE(rerr);
    const std::string tar(gopp::asStringView(tarBytes));
    // rev1.tar.xz last: it is also built, which a machine may not be able to.
    for (std::string file : {"rev1.txz", "rev1.tar.bz2", "rev1.tbz", "rev1.tar.zst", "rev1.tzst", "rev1.tar.lz4", "rev1.tar.xz"}) {
        SCOPED_TRACE(file);
        const std::string data = jolt::testing::Compressed(tar, jolt::testing::CompressionOf(file));
        ASSERT_NE(data, tar);
        serve("/pkgs/" + file, data);
        rootWorkspace({{url("/pkgs/" + file), hexOf(data)}});
        auto e = evaluate({"app"});
        ASSERT_EQ(e.exit_code, 0) << errors(e);
        EXPECT_TRUE(IsRegular(Join(remoteRoot(hexOf(data)), "zlib/jolt.build")));
        EXPECT_NE(instance(e, "zlib@linux-amd64-gcc"), nullptr);
        if (file != "rev1.tar.xz") continue;
        if (auto why = cantBuild()) GTEST_SKIP() << *why;
        auto r = build({"app"});
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_TRUE(ranTask(r, "zlib"));
        EXPECT_TRUE(ranTask(r, "app"));
        EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/out/app.txt")), "zlib\n");
    }
}

TEST_F(RemoteIncludeTest, DSL024_AnArchiveWithoutOneTopLevelDirectoryIsTheRoot) {
    // A .tar, not compressed, with two top-level entries.
    std::string plain;
    {
        auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
        auto tw = tar::NewWriter(buf);
        for (const auto& [name, text] : std::vector<std::pair<std::string, std::string>>{
                 {"jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n"},
                 {"rules/pkg.rules", pkgRules},
                 {"zlib/jolt.build", "task zlib {\n  use rule.pkg.copy { src = \"data.txt\" }\n}\n"},
                 {"zlib/data.txt", "zlib\n"},
                 {"README", "two top-level entries\n"}}) {
            tar::Header h;
            h.Name = gopp::string(name);
            h.Typeflag = tar::TypeReg;
            h.Mode = 0644;
            h.Size = static_cast<gopp::int64>(text.size());
            ASSERT_FALSE(tw->WriteHeader(h));
            ASSERT_FALSE(gopp::io::WriteString(*tw, text).second);
        }
        ASSERT_FALSE(tw->Close());
        plain = std::string(gopp::asStringView(buf->Bytes()));
    }
    serve("/pkgs/flat.tar", plain);
    rootWorkspace({{url("/pkgs/flat.tar"), hexOf(plain)}});
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(IsRegular(Join(remoteRoot(hexOf(plain)), "README")));
    EXPECT_NE(instance(r, "zlib@linux-amd64-gcc"), nullptr);
}

TEST_F(RemoteIncludeTest, DSL024_ARootWithoutAJoltWorkspaceIsAnErrorNamingTheUrl) {
    std::string bare = archive("pkgs-rev1", {{"jolt.workspace", ""}});
    serve("/pkgs/bare.tar.gz", bare);
    rootWorkspace({{url("/pkgs/bare.tar.gz"), hexOf(bare)}});
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find(url("/pkgs/bare.tar.gz") + " holds no jolt.workspace"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(remoteRoot(hexOf(bare))));
}

// ENGINE-017 rule 7: a remote include that can't be fetched or unpacked,
// or holds no jolt.workspace, is an error in the recipes, which editing
// jolt.workspace fixes: jolt monitor keeps watching after it.
TEST_F(RemoteIncludeTest, ENGINE017_Rule7_ARemoteIncludeThatCantBeLoadedIsARecipeError) {
    rootWorkspace({{url("/pkgs/missing.tar.gz"), hexOf(rev1)}});
    auto fetched = evaluate({"app"});
    EXPECT_EQ(fetched.exit_code, 2) << errors(fetched);
    EXPECT_TRUE(fetched.recipe_error) << errors(fetched);
    std::string other = archive("pkgs-rev1", {{"zlib/data.txt", "other\n"}});
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(other)}});  // a sha256 that differs from the archive's
    auto hashed = evaluate({"app"});
    EXPECT_EQ(hashed.exit_code, 2) << errors(hashed);
    EXPECT_TRUE(hashed.recipe_error) << errors(hashed);
    std::string bare = archive("pkgs-rev1", {{"jolt.workspace", ""}});
    serve("/pkgs/bare.tar.gz", bare);
    rootWorkspace({{url("/pkgs/bare.tar.gz"), hexOf(bare)}});
    auto empty = evaluate({"app"});
    EXPECT_EQ(empty.exit_code, 2) << errors(empty);
    EXPECT_TRUE(empty.recipe_error) << errors(empty);
}

TEST_F(RemoteIncludeTest, DSL024_AUrlThatCantBeFetchedIsAnErrorNamingTheUrlAndTheReason) {
    rootWorkspace({{url("/pkgs/missing.tar.gz"), hexOf(rev1)}});
    auto r = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(ran(r).empty());
    EXPECT_NE(errors(r).find(url("/pkgs/missing.tar.gz")), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("status 404"), std::string::npos) << errors(r);
}

TEST_F(RemoteIncludeTest, DSL024_TwoRemoteIncludesWithOneTaskNameAreAnError) {
    std::string other = archive("other", {{"curl/jolt.build", ""}, {"curl/data.txt", ""}});
    serve("/pkgs/other.tar.gz", other);
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(rev1)}, {url("/pkgs/other.tar.gz"), hexOf(other)}});
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("the task \"zlib\" is defined twice"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("zlib/jolt.build line 1 of " + url("/pkgs/rev1.tar.gz")), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("zlib/jolt.build line 1 of " + url("/pkgs/other.tar.gz")), std::string::npos) << errors(r);
}

TEST_F(RemoteIncludeTest, DSL024_TwoRemoteIncludesWithOneTaskNameAreAnErrorEvenWhenTheRootDefinesIt) {
    write("zlib/jolt.build", "task zlib {\n  use rule.root.copy { src = \"root-data.txt\" }\n}\n");
    std::string other = archive("other", {{"curl/jolt.build", ""}, {"curl/data.txt", ""}});
    serve("/pkgs/other.tar.gz", other);
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(rev1)}, {url("/pkgs/other.tar.gz"), hexOf(other)}});
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("the task \"zlib\" is defined twice"), std::string::npos) << errors(r);
}

TEST_F(RemoteIncludeTest, DSL024_ADirectoryIncludeOfTheRootReplacesARemoteIncludesTask) {
    write("third_party/zlib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("third_party/zlib/rules/pkg.rules", pkgRules);
    write("third_party/zlib/jolt.build", "task zlib {\n  use rule.pkg.copy { src = \"mine.txt\" }\n}\n");
    write("third_party/zlib/mine.txt", "mine\n");
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(rev1)}}, {"third_party/zlib"});
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(args(instance(r, "zlib@linux-amd64-gcc")).find("copy third_party/zlib/mine.txt"), std::string::npos) << args(instance(r, "zlib@linux-amd64-gcc"));
    EXPECT_NE(notes(r).find("the task \"zlib\" at third_party/zlib/jolt.build line 1 replaces"), std::string::npos) << notes(r);
}

TEST_F(RemoteIncludeTest, DSL024_ARemoteIncludesOwnIncludeEntriesAreFollowed) {
    std::string inner = archive("inner", {{"zlib/jolt.build", ""}, {"zlib/data.txt", ""}, {"curl/jolt.build", ""}, {"curl/data.txt", ""},
                                          {"brotli/jolt.build", "task brotli {\n  use rule.pkg.copy { src = \"data.txt\" }\n}\n"},
                                          {"brotli/data.txt", "brotli\n"}});
    serve("/pkgs/inner.tar.gz", inner);
    std::string outer = archive("outer", {{"jolt.workspace", "workspace {\n  include = [\"sub\", { url = \"" + url("/pkgs/inner.tar.gz") + "\", sha256 = \"" +
                                                                 hexOf(inner) + "\" }]\n  rules   = \"rules\"\n}\n"},
                                          {"sub/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n"},
                                          {"sub/rules/pkg.rules", pkgRules},
                                          {"sub/jolt.build", "task sub {\n  use rule.pkg.copy { src = \"data.txt\" }\n  requires = [brotli, zlib]\n}\n"},
                                          {"sub/data.txt", "sub\n"}});
    serve("/pkgs/outer.tar.gz", outer);
    rootWorkspace({{url("/pkgs/outer.tar.gz"), hexOf(outer)}});
    auto r = evaluate({"sub"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(instance(r, "brotli@linux-amd64-gcc"), nullptr);
    EXPECT_NE(instance(r, "zlib@linux-amd64-gcc"), nullptr);
}

TEST_F(RemoteIncludeTest, DSL024_TheSameArchiveIncludedTwiceIsAnError) {
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(rev1)}, {url("/pkgs/rev1.tar.gz?again"), hexOf(rev1)}});
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("is included twice"), std::string::npos) << errors(r);
}

// Rule 8: the build writes nothing into the unpacked archive.
TEST_F(RemoteIncludeTest, DSL024_ARemoteIncludeIsReadOnlyToTheBuild) {
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    ASSERT_EQ(evaluate({"app"}).exit_code, 0);
    auto before = listing(remoteRoot(hexOf(rev1)));
    auto r = build({"app", "curl"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(listing(remoteRoot(hexOf(rev1))), before);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/curl/pkg/pkg.txt")));
}

// ---- security: DOWNLOAD-001's checks and CACHE-004's links

TEST_F(RemoteIncludeTest, DSL024_AnEntryWithAnAbsolutePathIsAnError) {
    std::string evil = archive("pkgs-rev1", {}, {Entry{"/etc/evil", "evil\n"}});
    serve("/pkgs/evil.tar.gz", evil);
    rootWorkspace({{url("/pkgs/evil.tar.gz"), hexOf(evil)}});
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("\"/etc/evil\" has an absolute path"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(remoteRoot(hexOf(evil))));
}

TEST_F(RemoteIncludeTest, DSL024_AnEntryThatLeavesTheTopLevelDirectoryIsAnError) {
    std::string evil = archive("pkgs-rev1", {}, {Entry{"pkgs-rev1/../../evil", "evil\n"}});
    serve("/pkgs/evil.tar.gz", evil);
    rootWorkspace({{url("/pkgs/evil.tar.gz"), hexOf(evil)}});
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("\"pkgs-rev1/../../evil\" leaves the tree"), std::string::npos) << errors(r);
}

TEST_F(RemoteIncludeTest, DSL024_ASymbolicLinkLeadingOutsideTheTreeIsAnError) {
    for (const std::string& target : {std::string("../../../../etc/passwd"), std::string("../outside")}) {
        std::string evil = archive("pkgs-rev1", {}, {Entry{"pkgs-rev1/zlib/evil", "", tar::TypeSymlink, target}});
        serve("/pkgs/evil.tar.gz", evil);
        rootWorkspace({{url("/pkgs/evil.tar.gz"), hexOf(evil)}});
        auto r = evaluate({"app"});
        EXPECT_EQ(r.exit_code, 2) << target;
        EXPECT_NE(errors(r).find(url("/pkgs/evil.tar.gz")), std::string::npos) << errors(r);
        EXPECT_NE(errors(r).find("zlib/evil\""), std::string::npos) << errors(r);
        EXPECT_FALSE(Exists(remoteRoot(hexOf(evil))));
    }
}

TEST_F(RemoteIncludeTest, DSL024_AHardLinkLeadingOutsideTheTreeIsAnError) {
    std::string evil = archive("pkgs-rev1", {}, {Entry{"pkgs-rev1/zlib/hard", "", tar::TypeLink, "../etc/passwd"}});
    serve("/pkgs/evil.tar.gz", evil);
    rootWorkspace({{url("/pkgs/evil.tar.gz"), hexOf(evil)}});
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("\"pkgs-rev1/zlib/hard\""), std::string::npos) << errors(r);
}

TEST_F(RemoteIncludeTest, DSL024_SymbolicLinksStayLinksAndAbsoluteTargetsAreRewritten) {
    // Counted from the archive's root, which is the top-level directory.
    std::string linked = archive("pkgs-rev1", {}, {Entry{"pkgs-rev1/zlib/rel", "", tar::TypeSymlink, "data.txt"},
                                                   Entry{"pkgs-rev1/zlib/abs", "", tar::TypeSymlink, "/zlib/data.txt"}});
    serve("/pkgs/linked.tar.gz", linked);
    rootWorkspace({{url("/pkgs/linked.tar.gz"), hexOf(linked)}});
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string zlib = Join(remoteRoot(hexOf(linked)), "zlib");
    ASSERT_TRUE(IsSymlink(Join(zlib, "rel")));
    EXPECT_EQ(Readlink(Join(zlib, "rel")), "data.txt");
    ASSERT_TRUE(IsSymlink(Join(zlib, "abs")));
    EXPECT_EQ(Readlink(Join(zlib, "abs")), "data.txt");
    EXPECT_EQ(readFile(Join(zlib, "abs")), "zlib\n");
}

// ---- unit tests of the rules a remote include adds

TEST(DSL024, ATaskOfTheRootOrADirectoryIncludeReplacesARemoteIncludesTask) {
    EXPECT_EQ(ResolveTaskClash(/*first_remote=*/true, /*second_remote=*/false), TaskClash::use_second);
    EXPECT_EQ(ResolveTaskClash(false, true), TaskClash::keep_first);
}

TEST(DSL024, TwoDefinitionsOfTheSameKindAreAnError) {
    EXPECT_EQ(ResolveTaskClash(true, true), TaskClash::error);    // two remote includes
    EXPECT_EQ(ResolveTaskClash(false, false), TaskClash::error);  // the root and a directory include (DSL-022)
}

// git archive, which GitHub's and GitLab's archives come from, starts a tar
// with a global header that holds the commit: it isn't an entry.
TEST_F(RemoteIncludeTest, DSL024_AnArchiveOfGitArchive) {
    std::string top = "pkgs-0a1b2c3d";
    const std::string body = archive(top, {}, {}, "0a1b2c3d4e5f60718293a4b5c6d7e8f901234567");
    serve("/archive/0a1b2c3d.tar.gz", body);
    rootWorkspace({{url("/archive/0a1b2c3d.tar.gz"), hexOf(body)}});
    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/out/app.txt")), "zlib\n");
    EXPECT_FALSE(gopp::os::Stat(Join(ws, ".jolt/remote/" + hexOf(body) + "/" + top)).first);
}

TEST(DSL024, TheOneTopLevelDirectoryIsTheRoot) {
    using jolt::download::Entry;
    using jolt::download::TopDirectory;
    EXPECT_EQ(TopDirectory({{"pkgs-rev1/", true}, {"pkgs-rev1/jolt.workspace"}, {"pkgs-rev1/a/b"}}), "pkgs-rev1");
    EXPECT_EQ(TopDirectory({{"pkgs-rev1/jolt.workspace"}, {"./pkgs-rev1/a/b"}}), "pkgs-rev1");  // without its own entry
    EXPECT_EQ(TopDirectory({{"pkgs-rev1/jolt.workspace"}, {"README"}}), std::nullopt);         // a file at the root
    EXPECT_EQ(TopDirectory({{"a/jolt.workspace"}, {"b/jolt.workspace"}}), std::nullopt);
    EXPECT_EQ(TopDirectory({{"pkgs"}}), std::nullopt);  // one file, not a directory
    EXPECT_EQ(TopDirectory({{"../x"}, {"../y"}}), std::nullopt);
    EXPECT_EQ(TopDirectory({{"/abs/x"}, {"/abs/y"}}), std::nullopt);
    EXPECT_EQ(TopDirectory({}), std::nullopt);
}

// DSL-030 rule 6: a task that a remote include's entry hides, whose name
// another workspace's task also has, is named <name> in <url>.
TEST_F(RemoteIncludeTest, DSL030_S12_AHiddenTaskOfARemoteIncludeIsNamedWithItsUrl) {
    // Another remote include defines zlib, and not curl.
    std::string other = archive("pkgs-other", {{"curl/jolt.build", ""}, {"curl/data.txt", ""}});
    serve("/pkgs/other.tar.gz", other);
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ url = \"" + url("/pkgs/rev1.tar.gz") + "\", sha256 = \"" +
                                hexOf(rev1) + "\", tasks = [\"curl\"] }, { url = \"" + url("/pkgs/other.tar.gz") + "\", sha256 = \"" + hexOf(other) +
                                "\" }]\n  rules          = \"rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                                "  toolchain = \"gcc\"\n}\n");
    auto r = evaluate({"curl", "app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* curl = instance(r, "curl@linux-amd64-gcc");
    ASSERT_NE(curl, nullptr);
    EXPECT_EQ(curl->deps, std::vector<std::string>{"zlib in " + url("/pkgs/rev1.tar.gz") + "@linux-amd64-gcc"});
    // app gets the other include's zlib.
    EXPECT_EQ(instance(r, "app@linux-amd64-gcc")->deps, std::vector<std::string>{"zlib@linux-amd64-gcc"});
}

// DSL-024 rule 3: a remote include that can't be loaded is an error found
// before the build starts, with exit code 2 (ENGINE-003 rule 13).
TEST_F(RemoteIncludeTest, DSL024_S09_ARemoteIncludeThatCantBeLoadedExitsWithCode2) {
    std::string other = archive("pkgs-rev1", {{"zlib/data.txt", "other\n"}});
    rootWorkspace({{url("/pkgs/rev1.tar.gz"), hexOf(other)}});  // a sha256 that differs from the archive's
    auto r = build({});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_TRUE(ran(r).empty());
    EXPECT_NE(errors(r).find(hexOf(other)), std::string::npos) << errors(r);
}

// DSL-030 rule 9: a task that an include entry's tasks hides is never
// replaced by the root's task of the same name; the hidden one is named
// <name> in <url> (rule 6).
TEST_F(RemoteIncludeTest, DSL030_S14_TheRootDoesntReplaceATaskARemoteIncludeHides) {
    // protobuf copies the artifact of the zlib it requires.
    const std::string useRule = "\nrule pkg.use {\n  use host.jolttest\n  job {\n    inputs  = deps.pkg.files\n    outputs = [\"use.txt\"]\n"
                                "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"copy\"] + deps.pkg.files + [\"${out}/use.txt\"]\n  }\n"
                                "  export pkg { files = outputs(\".txt\") }\n}\n";
    std::string proto = archive("proto", {{"protobuf/jolt.build", "task protobuf {\n  use rule.pkg.use\n  requires = [zlib]\n}\n"},
                                          {"rules/pkg.rules", std::string(pkgRules) + useRule}});
    serve("/proto.tar.gz", proto);
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ url = \"" + url("/proto.tar.gz") + "\", sha256 = \"" +
                                hexOf(proto) + "\", tasks = [\"protobuf\"] }]\n  rules          = \"rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("zlib/jolt.build", "task zlib {\n  use rule.root.copy { src = \"root-data.txt\" }\n}\n");
    write("zlib/root-data.txt", "root zlib\n");
    auto r = evaluate({"protobuf", "zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const std::string hidden = "zlib in " + url("/proto.tar.gz") + "@linux-amd64-gcc";
    const InstanceInfo* protobuf = instance(r, "protobuf@linux-amd64-gcc");
    ASSERT_NE(protobuf, nullptr);
    EXPECT_EQ(protobuf->deps, std::vector<std::string>{hidden});
    ASSERT_NE(instance(r, hidden), nullptr);
    EXPECT_NE(args(instance(r, hidden)).find("copy .jolt/remote/" + hexOf(proto) + "/zlib/data.txt"), std::string::npos) << args(instance(r, hidden));
    ASSERT_NE(instance(r, "zlib@linux-amd64-gcc"), nullptr);
    EXPECT_NE(args(instance(r, "zlib@linux-amd64-gcc")).find("root-data.txt"), std::string::npos) << args(instance(r, "zlib@linux-amd64-gcc"));
    // No note says that the root's zlib replaces the hidden one.
    EXPECT_EQ(notes(r).find("replaces"), std::string::npos) << notes(r);
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto b = build({"protobuf", "zlib"});
    ASSERT_EQ(b.exit_code, 0) << errors(b) << printed;
    EXPECT_TRUE(ranTask(b, "zlib in " + url("/proto.tar.gz"))) << ::testing::PrintToString(ran(b));
    EXPECT_TRUE(ranTask(b, "zlib")) << ::testing::PrintToString(ran(b));
    // protobuf got the remote include's zlib; the root's zlib is its own.
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/protobuf/pkg/use.txt")), "zlib\n");
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/zlib/pkg/pkg.txt")), "root zlib\n");
}
