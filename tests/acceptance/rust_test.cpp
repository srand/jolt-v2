// End-to-end tests of rule.rust.executable and rule.rust.test (RUST-001,
// RUST-002) and of the primitive rust.crates (RUST-003), with the rustc and
// cargo on PATH. Crates come from a registry implemented in the test
// program (HTTPS with a test certificate, through a transport that sends
// static.crates.io's requests to it), never from crates.io. They skip with
// a message on a machine without rustc and cargo.
//
// A Rust program links with its configuration's C/C++ toolchain. In the
// Nix shell (shell.nix) gcc targets musl, so the tests of the gnu target
// define a toolchain of the glibc gcc that the shell has as
// x86_64-unknown-linux-gnu-gcc, and its g++; elsewhere they use gcc.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/fingerprint.hpp"
#include "ident/run.hpp"
#include "ident/rust.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <regex>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

// A program on PATH, if there is one.
std::optional<std::string> onPath(const std::string& name) {
    std::string p(gopp::os::Getenv("PATH").view());
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t c = p.find(':', k);
        std::string dir = p.substr(k, c == std::string::npos ? std::string::npos : c - k);
        if (!dir.empty() && IsRegular(Join(dir, name)) && jolt::testing::IsExecutable(Join(dir, name))) return Join(dir, name);
        if (c == std::string::npos) break;
        k = c + 1;
    }
    return std::nullopt;
}

std::string hexSha256(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto b : sum) {
        auto c = static_cast<unsigned char>(b);
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// A .crate file: a gzip-compressed tar archive of <name>-<version>/.
std::string crateOf(const std::string& dir, const std::vector<std::pair<std::string, std::string>>& files) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = gopp::tar::NewWriter(zw);
    for (const auto& [name, text] : files) {
        gopp::tar::Header h;
        h.Typeflag = gopp::tar::TypeReg;
        h.Name = gopp::string(dir + "/" + name);
        h.Size = static_cast<std::int64_t>(text.size());
        h.Mode = 0644;
        EXPECT_FALSE(tw->WriteHeader(h));
        EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
    }
    EXPECT_FALSE(tw->Close());
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// serde 1.0.210 of the scenarios (RUST-003): a crate of that name and
// version made by the test, with a function the program calls.
const std::string serdeToml = "[package]\nname = \"serde\"\nversion = \"1.0.210\"\nedition = \"2021\"\n";
const std::string serdeLib = "pub fn greeting() -> &'static str { \"hello from serde\" }\n";

// A crate named cc that builds C sources as the cc crate does, by its
// environment: CC, CFLAGS and AR (RUST-001 S04). The real cc crate reads
// the same variables.
const std::string ccToml = "[package]\nname = \"cc\"\nversion = \"1.1.0\"\nedition = \"2021\"\n";
const std::string ccLib = R"(use std::env;
use std::path::PathBuf;
use std::process::Command;

pub struct Build { files: Vec<PathBuf> }

impl Build {
    pub fn new() -> Build { Build { files: Vec::new() } }
    pub fn file<P: AsRef<std::path::Path>>(&mut self, p: P) -> &mut Build { self.files.push(p.as_ref().to_path_buf()); self }
    pub fn compile(&mut self, name: &str) {
        let out = PathBuf::from(env::var("OUT_DIR").unwrap());
        let cc = env::var("CC").expect("CC");
        let ar = env::var("AR").expect("AR");
        let cflags = env::var("CFLAGS").unwrap_or_default();
        let mut objects = Vec::new();
        for (k, f) in self.files.iter().enumerate() {
            let o = out.join(format!("{}{}.o", name, k));
            let st = Command::new(&cc).args(cflags.split_whitespace()).arg("-fPIC").arg("-c").arg(f).arg("-o").arg(&o).status().expect("CC runs");
            assert!(st.success(), "CC failed");
            objects.push(o);
        }
        let lib = out.join(format!("lib{}.a", name));
        let st = Command::new(&ar).arg("crs").arg(&lib).args(&objects).status().expect("AR runs");
        assert!(st.success(), "AR failed");
        println!("cargo:rustc-link-search=native={}", out.display());
        println!("cargo:rustc-link-lib=static={}", name);
    }
}
)";

// The lines of a Cargo.lock of version 4 for the packages, as cargo writes
// them: (name, version, checksum or "" for a workspace package, dependencies).
struct Locked {
    std::string name, version, checksum;
    std::vector<std::string> deps;
};
std::string cargoLock(const std::vector<Locked>& packages) {
    std::string out = "# This file is automatically @generated by Cargo.\n# It is not intended for manual editing.\nversion = 4\n";
    for (const auto& p : packages) {
        out += "\n[[package]]\nname = \"" + p.name + "\"\nversion = \"" + p.version + "\"\n";
        if (!p.checksum.empty()) out += "source = \"registry+https://github.com/rust-lang/crates.io-index\"\nchecksum = \"" + p.checksum + "\"\n";
        if (!p.deps.empty()) {
            out += "dependencies = [\n";
            for (const auto& d : p.deps) out += " \"" + d + "\",\n";
            out += "]\n";
        }
    }
    return out;
}

// Sends static.crates.io's requests to the test's registry.
class ToRegistry : public gopp::http::RoundTripper {
public:
    ToRegistry(gopp::ptr<gopp::http::RoundTripper> inner, std::string host) : inner_(std::move(inner)), host_(std::move(host)) {}
    std::pair<gopp::ptr<gopp::http::Response>, gopp::error> RoundTrip(gopp::http::Request& r) override {
        if (r.URL.Host == "static.crates.io") {
            r.URL.Host = gopp::string(host_);
            r.Host = gopp::string(host_);
        }
        return inner_->RoundTrip(r);
    }

private:
    gopp::ptr<gopp::http::RoundTripper> inner_;
    std::string host_;
};

class RustTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    // What the jobs' commands wrote to stdout and to stderr (ENGINE-006
    // rules 7 and 28).
    std::string jobStdout, jobStderr;
    std::string cxx;  // the C/C++ toolchain of the gnu target's configuration
    // The definition of the glibc gcc, if the machine has one as
    // x86_64-unknown-linux-gnu-gcc: the toolchain gnu, also the builtin
    // configuration host's (host_toolchain), which links build scripts and
    // procedural macros for rustc's host triple when the target is musl
    // (RUST-001 rule 8, DSL-011).
    std::string gnuDef;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::string serdeCrate, ccCrate;

    void SetUp() override {
        if (!onPath("rustc") || !onPath("cargo")) GTEST_SKIP() << "no rustc and cargo on PATH: the Rust rules aren't tested (RUST-001)";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "rust-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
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
        serdeCrate = crateOf("serde-1.0.210", {{"Cargo.toml", serdeToml}, {"src/lib.rs", serdeLib}});
        ccCrate = crateOf("cc-1.1.0", {{"Cargo.toml", ccToml}, {"src/lib.rs", ccLib}});
        served["/crates/serde/serde-1.0.210.crate"] = serdeCrate;
        served["/crates/cc/cc-1.1.0.crate"] = ccCrate;
        // The gnu target links with a glibc gcc.
        cxx = "gcc";
        if (auto gnu = onPath("x86_64-unknown-linux-gnu-gcc")) {
            // Its g++ is beside the gcc the name links to (shell.nix).
            const std::string gcc = Canonical(*gnu);
            cxx = "gnu";
            gnuDef = "toolchain gnu : gcc {\n  cc  = \"" + gcc + "\"\n  cxx = \"" + Join(gcc.substr(0, gcc.rfind('/')), "g++") + "\"\n}\n";
        }
        workspace("[\"" + cxx + "\", \"rust\"]", "");
        write("tool/jolt.build", "task tool {\n  use rule.rust.executable\n}\n");
        write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
        write("tool/Cargo.lock", cargoLock({{"tool", "0.1.0", "", {}}}));
        write("tool/src/main.rs", "fn main() {\n    println!(\"hello\");\n}\n");
    }
    void TearDown() override {
        if (server) server->Close();
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
    }

    // jolt.workspace with the configuration linux-amd64 of toolchain, and
    // the definitions, with gnu's, the host's toolchain, if there is one.
    void workspace(const std::string& toolchain, const std::string& definitions) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n" +
                                    std::string(gnuDef.empty() ? "" : "  host_toolchain = \"gnu\"\n") +
                                    "  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                    "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n");
        const std::string all = gnuDef + definitions;
        write("rules/toolchains.rules", all.empty() ? std::string("# none\n") : all);
    }
    // Whether the rustc on PATH has the standard library of target.
    static bool hasTarget(const std::string& target) {
        auto sysroot = jolt::ident::Output({"rustc", "--print", "sysroot"});
        if (!sysroot) return false;
        sysroot->erase(sysroot->find_last_not_of("\n") + 1);
        return IsDir(Join(*sysroot, "lib/rustlib/" + target + "/lib"));
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    int verbosity = 0;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        jobStdout.clear();
        jobStderr.clear();
        SessionOptions o;
        o.verbosity = verbosity;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.print_job = [this](const std::string& line, const std::vector<jolt::sandbox::OutputPart>& output) {
            printed += line + jolt::sandbox::JoinOutput(output);
            for (const auto& p : output) (p.to_stderr ? jobStderr : jobStdout) += p.data;
        };
        o.http.transport = gopp::make_ptr<ToRegistry>(server->Client().Transport, server->URL.str().substr(std::string_view("https://").size()));
        o.http.waits = {};
        return RunSession(o);
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
    static bool ranOne(const SessionResult& r, const std::string& part) {
        auto names = ran(r);
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return n.find(part) != std::string::npos; });
    }
    static std::size_t ranCount(const SessionResult& r, const std::string& part) {
        auto names = ran(r);
        return static_cast<std::size_t>(std::count_if(names.begin(), names.end(), [&](const std::string& n) { return n.find(part) != std::string::npos; }));
    }
    // The run arguments of the jobs of a kind, as text, one per line.
    static std::string command(const SessionResult& r, const std::string& kind) {
        std::string out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind != kind) continue;
                for (const auto& a : j.run) out += plain(a) + "\n";
            }
        }
        return out;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64", rel); }
    std::string runProgram(const std::string& p) { return jolt::ident::Output({p}).value_or("(failed)"); }

    // tool with the dependency serde 1.0.210 from crates.io (RUST-003).
    void withSerde() {
        write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n[dependencies]\nserde = \"1.0\"\n");
        write("tool/Cargo.lock", cargoLock({{"serde", "1.0.210", hexSha256(serdeCrate), {}}, {"tool", "0.1.0", "", {"serde"}}}));
        write("tool/src/main.rs", "fn main() {\n    println!(\"{}\", serde::greeting());\n}\n");
    }

    // The workspace of RUST-002: the packages parse and store, with tests.
    void testWorkspace(bool failing = false) {
        write("jolt.build", "task tool.test {\n  param filter: string = \"\"\n  param parallel: bool = false\n  use rule.rust.test {\n    workspace = \"tool\"\n"
                            "    filter    = filter\n    parallel  = parallel\n  }\n}\n");
        Remove(Join(ws, "tool/jolt.build"));
        Remove(Join(ws, "tool/src/main.rs"));
        write("tool/Cargo.toml", "[workspace]\nmembers = [\"parse\", \"store\"]\nresolver = \"2\"\n");
        write("tool/Cargo.lock", cargoLock({{"parse", "0.1.0", "", {}}, {"store", "0.1.0", "", {}}}));
        write("tool/parse/Cargo.toml", "[package]\nname = \"parse\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
        write("tool/parse/src/lib.rs", std::string("pub fn escape(s: &str) -> String {\n    s.replace('<', \"&lt;\")\n}\n\n#[cfg(test)]\nmod tests {\n"
                                                   "    #[test]\n    fn escape() {\n        assert_eq!(super::escape(\"a<b\"), \"") +
                                           (failing ? "wrong" : "a&lt;b") + "\");\n    }\n\n    #[test]\n    fn other() {}\n}\n");
        write("tool/store/Cargo.toml", "[package]\nname = \"store\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
        write("tool/store/src/lib.rs", "pub fn put(k: &str) -> String {\n    k.to_string()\n}\n\n#[cfg(test)]\nmod tests {\n    #[test]\n    fn put() {\n"
                                       "        assert_eq!(super::put(\"a\"), \"a\");\n    }\n}\n");
    }
};

}  // namespace

// ---- RUST-001

TEST_F(RustTest, RUST001_S01_ARustBinaryIsBuiltAndPublishedAsTheTasksProgram) {
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranCount(r, "rust.build tool"), 1u) << printed;
    std::string cmd = command(r, "rust.build");
    std::string line = cmd;
    std::replace(line.begin(), line.end(), '\n', ' ');
    EXPECT_NE(line.find("-- build --offline --locked --release --target x86_64-unknown-linux-gnu --bin tool"), std::string::npos) << cmd;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello\n");
}

// IDENT-003 rule 1 and S08, ENGINE-006 rule 23: the rust toolchain's
// discovery is reported as toolchain.discover <configuration> rust, at the
// default level when rustc ran; the next build keeps it, and says so at the
// verbose level.
TEST_F(RustTest, IDENT003_S08_ARustToolchainsDiscoveryIsKeptToo) {
    // rustup's proxy is never kept (rule 8, S09).
    if (jolt::ident::IsRustupProxy(*onPath("rustc")) || jolt::ident::IsRustupProxy(*onPath("cargo"))) {
        GTEST_SKIP() << "the rustc or cargo on PATH is rustup's proxy, which isn't kept (IDENT-003 rule 8)";
    }
    auto first = run({"tool"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_NE(printed.find("succeeded toolchain.discover linux-amd64 rust ("), std::string::npos) << printed;
    const std::uint64_t before = jolt::ident::ToolchainDiscoveries();
    verbosity = 1;
    auto again = run({"tool"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(jolt::ident::ToolchainDiscoveries(), before) << "a driver ran to discover a toolchain:\n" << printed;
    EXPECT_TRUE(std::regex_search(printed, std::regex("(^|\n)succeeded toolchain\\.discover linux-amd64 rust: kept \\([0-9.]+ s\\)\n"))) << printed;
    // The same toolchain identity: nothing runs again (rule 7).
    EXPECT_TRUE(ran(again).empty()) << printed;
    verbosity = 0;
    auto quiet = run({"tool"});
    ASSERT_EQ(quiet.exit_code, 0) << errors(quiet) << printed;
    EXPECT_EQ(printed.find("toolchain.discover"), std::string::npos) << printed;
}

// ENGINE-006 rules 7 and 28: rustc's error, which cargo prints on stderr,
// reaches the client as the job's stderr, through Jolt's Rust helper.
TEST_F(RustTest, ENGINE006_ACompileErrorOfRustcIsTheJobsStderr) {
    write("tool/src/main.rs", "fn main() {\n    let n: u32 = \"one\";\n    println!(\"{}\", n);\n}\n");
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(jobStderr.find("error[E0308]"), std::string::npos) << "stderr:\n" << jobStderr << "\nstdout:\n" << jobStdout;
    EXPECT_EQ(jobStdout.find("error[E0308]"), std::string::npos) << jobStdout;
}

TEST_F(RustTest, RUST001_S02_EditingARustSourceBuildsTheBinaryAgain) {
    ASSERT_EQ(run({"tool"}).exit_code, 0) << printed;
    write("tool/src/main.rs", "fn main() {\n    println!(\"hello again\");\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "rust.build tool")) << printed;
    EXPECT_FALSE(ranOne(r, "rust.crates")) << printed;  // found in the cache
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello again\n");
}

TEST_F(RustTest, RUST001_S03_AToolchainDefinitionSetsTheTarget) {
    // musl's programs link with the gcc on PATH, which targets musl in
    // the Nix shell.
    workspace("[\"gcc\", \"rust-musl\"]", "toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n");
    auto r = run({"tool"});
    std::string cmd = command(r, "rust.build");
    EXPECT_NE(cmd.find("--target\nx86_64-unknown-linux-musl\n"), std::string::npos) << cmd;
    auto sysroot = jolt::ident::Output({"rustc", "--print", "sysroot"});
    ASSERT_TRUE(sysroot);
    sysroot->erase(sysroot->find_last_not_of("\n") + 1);
    if (!IsDir(Join(*sysroot, "lib/rustlib/x86_64-unknown-linux-musl/lib"))) {
        // A target whose standard library the toolchain doesn't have fails
        // the job, naming the toolchain and the target (RUST-001 rule 1).
        ASSERT_NE(r.exit_code, 0) << printed;
        EXPECT_NE(errors(r).find("the rust toolchain \"rust-musl\""), std::string::npos) << errors(r);
        EXPECT_NE(errors(r).find("has no standard library for the target x86_64-unknown-linux-musl"), std::string::npos) << errors(r);
        GTEST_SKIP() << "the rustc on PATH has no standard library for x86_64-unknown-linux-musl: the program isn't run";
    }
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello\n");
}

TEST_F(RustTest, RUST001_S04_ABuildScriptCompilesCAgainstADependency) {
    write("crc/jolt.build", "task crc {\n  use rule.cxx.library\n  cxx.sources = [\"crc.c\"]\n  cxx.headers = [\"include/crc.h\"]\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("crc/include/crc.h", "unsigned crc_of(unsigned x);\n");
    write("crc/crc.c", "#include \"crc.h\"\nunsigned crc_of(unsigned x) { return x * 7; }\n");
    write("tool/jolt.build", "task tool {\n  requires = [crc]\n  use rule.rust.executable\n  rust.cc = true\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n[build-dependencies]\ncc = \"1.1\"\n");
    write("tool/Cargo.lock", cargoLock({{"cc", "1.1.0", hexSha256(ccCrate), {}}, {"tool", "0.1.0", "", {"cc"}}}));
    write("tool/build.rs", "fn main() {\n    cc::Build::new().file(\"shim.c\").compile(\"shim\");\n}\n");
    write("tool/shim.c", "#include \"crc.h\"\nunsigned shim_crc(unsigned x) { return crc_of(x) + 1; }\n");
    write("tool/src/main.rs", "extern \"C\" {\n    fn shim_crc(x: u32) -> u32;\n}\n\nfn main() {\n    println!(\"{}\", unsafe { shim_crc(6) });\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "rust.build");
    for (const char* s : {"--cc=${toolchain.cc}", "--ar=${toolchain.ar}", "--cflag=-I", "libcrc.a"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "43\n");
}

// DSL-037 rule 12: with cc = true, the C++ shared library the program
// links is in its lib artifact, found through its rpath $ORIGIN/../lib, also
// when bin's and lib's contents are copied to two sibling directories.
TEST_F(RustTest, DSL037_S18_ARustProgramsCxxSharedLibraryIsInItsLibArtifact) {
    write("core/jolt.build", "task core {\n  use rule.cxx.library\n  cxx.sources = [\"core.cpp\"]\n  cxx.headers = [\"core.h\"]\n  cxx.shared  = true\n}\n");
    write("core/core.h", "extern \"C\" unsigned core_of(unsigned x);\n");
    write("core/core.cpp", "#include \"core.h\"\nextern \"C\" unsigned core_of(unsigned x) { return x * 7; }\n");
    write("tool/jolt.build", "task tool {\n  requires = [core]\n  use rule.rust.executable\n  rust.cc = true\n}\n");
    write("tool/src/main.rs", "extern \"C\" {\n    fn core_of(x: u32) -> u32;\n}\n\nfn main() {\n    println!(\"{}\", unsafe { core_of(6) });\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(command(r, "rust.build").find("--link-arg=-Wl,-rpath,$ORIGIN/../lib"), std::string::npos) << command(r, "rust.build");
    EXPECT_EQ(ReadDirNames(out("tool/bin")), (std::vector<std::string>{"tool"}));
    EXPECT_EQ(ReadDirNames(out("tool/lib")), (std::vector<std::string>{"libcore.so"}));
    const std::string root = Join(Dir(ws), "root");
    for (const char* a : {"bin", "lib"}) {
        MkdirAll(Join(root, "usr", a));
        for (const auto& n : ReadDirNames(out(std::string("tool/") + a))) ASSERT_TRUE(CopyFile(Join(out(std::string("tool/") + a), n), Join(root, "usr", a, n)));
    }
    jolt::ident::OutputOptions o;
    o.unset = {"LD_LIBRARY_PATH"};
    EXPECT_EQ(jolt::ident::Output({Join(root, "usr/bin/tool")}, o).value_or("(failed)"), "42\n");
}

TEST_F(RustTest, RUST001_S05_ABuildScriptHasNoNetwork) {
    write("tool/build.rs", "fn main() {\n    if let Err(e) = std::net::TcpStream::connect(\"example.com:80\") {\n"
                           "        panic!(\"the build script couldn't reach the network: {}\", e);\n    }\n}\n");
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("rust.build tool"), std::string::npos) << errors(r);
    EXPECT_NE(printed.find("the build script couldn't reach the network"), std::string::npos) << printed;
}

TEST_F(RustTest, RUST001_S06_AConfigurationWithoutARustToolchainCantBuildRust) {
    workspace("\"gcc\"", "");
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"\"tool\"", "rule.rust.executable", "\"linux-amd64\"", "names no rust toolchain"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// Rule 3 and S15: the Cargo workspace's .cargo/config.toml is a declared
// input, passed with --config; the configuration of the directories above
// it, the Jolt workspace's and its parent's, isn't read, and would fail
// every compile.
TEST_F(RustTest, RUST001_S15_TheWorkspacesCargoConfigAppliesAndNoOtherDoes) {
    write("tool/.cargo/config.toml", "[env]\nGREETING = \"hello from config\"\n");
    write("tool/src/main.rs", "#[cfg(from_parent)]\ncompile_error!(\"a parent's .cargo/config.toml was read\");\n\n"
                              "fn main() {\n    println!(\"{}\", env!(\"GREETING\"));\n}\n");
    const std::string parent = "[build]\nrustflags = [\"--cfg\", \"from_parent\"]\n";
    write(".cargo/config.toml", parent);
    WriteFile(Join(base, ".cargo/config.toml"), parent);
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "rust.build");
    EXPECT_NE(cmd.find("--cargo-config=tool/.cargo/config.toml\n"), std::string::npos) << cmd;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello from config\n");
    // A declared input: changing it builds the binary again.
    write("tool/.cargo/config.toml", "[env]\nGREETING = \"hello again\"\n");
    r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "rust.build tool")) << printed;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello again\n");
}

// Rule 8 and S12: for the musl target, rustc's host triple
// x86_64-unknown-linux-gnu, the build script, host code, is linked with the
// glibc gcc that host_toolchain names, and the program with the
// configuration's gcc for musl. Linked with the gcc for musl, against the
// gnu standard library, the build script wouldn't link.
TEST_F(RustTest, RUST001_S12_BuildScriptsAreLinkedWithTheHostToolchainForRustcsHostTriple) {
    if (gnuDef.empty()) GTEST_SKIP() << "no x86_64-unknown-linux-gnu-gcc for the configuration host";
    if (!hasTarget("x86_64-unknown-linux-musl")) GTEST_SKIP() << "the rustc on PATH has no standard library for x86_64-unknown-linux-musl";
    workspace("[\"gcc\", \"rust-musl\"]", "toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n");
    write("tool/build.rs", "use std::io::Write;\n\nfn main() {\n    let out = std::env::var(\"OUT_DIR\").unwrap();\n"
                           "    let mut f = std::fs::File::create(std::path::Path::new(&out).join(\"greeting.rs\")).unwrap();\n"
                           "    writeln!(f, \"const GREETING: &str = \\\"hello from build.rs\\\";\").unwrap();\n}\n");
    write("tool/src/main.rs", "include!(concat!(env!(\"OUT_DIR\"), \"/greeting.rs\"));\n\nfn main() {\n    println!(\"{}\", GREETING);\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string notes;
    for (const auto& n : r.notes) notes += n + "\n";
    EXPECT_NE(notes.find("the builtin configuration host uses gnu"), std::string::npos) << notes;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello from build.rs\n");
}

// ---- RUST-002

// Rule 3 and S06: cargo test runs the doc tests with the rustdoc beside
// rustc (RUSTDOC), which has the standard library of the musl target.
TEST_F(RustTest, RUST002_S06_DocTestsRunWithTheRustdocBesideRustcForTheTarget) {
    if (!hasTarget("x86_64-unknown-linux-musl")) GTEST_SKIP() << "the rustc on PATH has no standard library for x86_64-unknown-linux-musl";
    auto rustc = onPath("rustc");
    if (!IsRegular(Join(Dir(Canonical(*rustc)), "rustdoc"))) GTEST_SKIP() << "no rustdoc beside " << Canonical(*rustc);
    testWorkspace();
    workspace("[\"gcc\", \"rust-musl\"]", "toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n");
    write("tool/parse/src/lib.rs", "/// Escapes `<`.\n///\n/// ```\n/// assert_eq!(parse::escape(\"a<b\"), \"a&lt;b\");\n/// ```\n"
                                   "pub fn escape(s: &str) -> String {\n    s.replace('<', \"&lt;\")\n}\n");
    auto r = run({"tool.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("Doc-tests parse"), std::string::npos) << printed;
    const std::string xml = ReadFile(out("tool.test/report/tool.test.xml"));
    EXPECT_NE(xml.find("escape (line 3)"), std::string::npos) << xml;
}

TEST_F(RustTest, RUST002_S01_WithoutParallelOneJobTestsTheWholeWorkspace) {
    testWorkspace();
    auto r = run({"tool.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranCount(r, "rust.test"), 1u) << printed;
    std::string cmd = command(r, "rust.test");
    EXPECT_NE(cmd.find("test\n--offline\n--locked\n"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("--workspace\n"), std::string::npos) << cmd;
    std::string xml = ReadFile(out("tool.test/report/tool.test.xml"));
    for (const char* s : {"parse::tests::escape", "parse::tests::other", "store::tests::put"}) EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
}

TEST_F(RustTest, RUST002_S02_WithParallelOnAListingJobCreatesOneTestJobPerPackage) {
    testWorkspace();
    auto r = run({"tool.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranCount(r, "rust.list"), 1u) << printed;
    EXPECT_TRUE(ranOne(r, "rust.test parse")) << printed;
    EXPECT_TRUE(ranOne(r, "rust.test store")) << printed;
    std::string xml = ReadFile(out("tool.test+parallel=true/report/tool.test.xml"));
    if (xml.empty()) xml = ReadFile(out("tool.test/report/tool.test.xml"));
    for (const char* s : {"parse::tests::escape", "store::tests::put"}) EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
}

TEST_F(RustTest, RUST002_S03_AFailedTestFailsTheBuildAndIsNamed) {
    testWorkspace(true);
    auto r = run({"tool.test:parallel=true"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"tool.test", "rust.test parse", "parse::tests::escape"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    // The job's line is followed by cargo test's output.
    auto at = printed.find("rust.test parse");
    ASSERT_NE(at, std::string::npos) << printed;
    EXPECT_NE(printed.find("panicked", at), std::string::npos) << printed;
}

// ENGINE-006 rules 7 and 28: the test binary's results, on stdout, stay
// the job's stdout, and cargo's own lines, on stderr, its stderr; the
// report, which reads them together, still names the test that failed.
TEST_F(RustTest, ENGINE006_CargoTestsStreamsStayApart) {
    testWorkspace(true);
    auto r = run({"tool.test"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("parse::tests::escape"), std::string::npos) << errors(r);
    EXPECT_NE(jobStdout.find("test result: FAILED"), std::string::npos) << jobStdout;
    EXPECT_NE(jobStderr.find("Running unittests"), std::string::npos) << jobStderr;
    EXPECT_EQ(jobStdout.find("Running unittests"), std::string::npos) << jobStdout;
}

TEST_F(RustTest, RUST002_S04_APassingPackageIsFoundInTheCache) {
    testWorkspace();
    ASSERT_EQ(run({"tool.test:parallel=true"}).exit_code, 0) << printed;
    write("tool/store/src/lib.rs", "pub fn put(k: &str) -> String {\n    format!(\"{}\", k)\n}\n\n#[cfg(test)]\nmod tests {\n    #[test]\n    fn put() {\n"
                                   "        assert_eq!(super::put(\"a\"), \"a\");\n    }\n}\n");
    auto r = run({"tool.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranOne(r, "rust.test parse")) << printed;
    EXPECT_TRUE(ranOne(r, "rust.test store")) << printed;
}

TEST_F(RustTest, RUST002_S05_AFilterForwardedFromTheCommandLineSelectsTests) {
    testWorkspace();
    auto r = run({"tool.test:filter=escape"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "rust.test");
    EXPECT_NE(cmd.find("--\nescape\n"), std::string::npos) << cmd;
    std::string xml = ReadFile(out("tool.test+filter=escape/report/tool.test.xml"));
    if (xml.empty()) xml = ReadFile(out("tool.test/report/tool.test.xml"));
    EXPECT_NE(xml.find("parse::tests::escape"), std::string::npos) << xml;
    EXPECT_EQ(xml.find("parse::tests::other"), std::string::npos) << xml;
}

// ---- RUST-003

TEST_F(RustTest, RUST003_S01_TheCratesOfCargoLockAreFetchedAndChecked) {
    withSerde();
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requests(), std::vector<std::string>{"/crates/serde/serde-1.0.210.crate"});
    EXPECT_EQ(ranCount(r, "rust.crates tool"), 1u) << printed;
    // The crates in the layout of cargo vendor, which cargo built with.
    const std::string vendored = out("tool/crates/serde-1.0.210");
    EXPECT_EQ(ReadFile(Join(vendored, "src/lib.rs")), serdeLib);
    EXPECT_NE(ReadFile(Join(vendored, ".cargo-checksum.json")).find(hexSha256(serdeCrate)), std::string::npos);
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello from serde\n");
}

TEST_F(RustTest, RUST003_S02_CratesAreFoundInTheCacheWhileCargoLockIsUnchanged) {
    withSerde();
    ASSERT_EQ(run({"tool"}).exit_code, 0) << printed;
    write("tool/src/main.rs", "fn main() {\n    println!(\"{}!\", serde::greeting());\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranOne(r, "rust.crates")) << printed;
    EXPECT_EQ(requests().size(), 1u);  // nothing more is fetched
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "hello from serde!\n");
}

TEST_F(RustTest, RUST003_S03_ACrateThatDoesntMatchItsChecksumFailsTheJob) {
    withSerde();
    const std::string other = crateOf("serde-1.0.210", {{"Cargo.toml", serdeToml}, {"src/lib.rs", "pub fn greeting() -> &'static str { \"evil\" }\n"}});
    {
        std::lock_guard lock(mu);
        served["/crates/serde/serde-1.0.210.crate"] = other;
    }
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("rust.crates"), std::string("serde 1.0.210"), hexSha256(serdeCrate), hexSha256(other)}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(IsRegular(out("tool/bin/tool")));
}

TEST_F(RustTest, RUST003_S04_AGitDependencyIsAnError) {
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n[dependencies]\nutil = { git = \"https://example.com/util\" }\n");
    write("tool/Cargo.lock", cargoLock({{"tool", "0.1.0", "", {"util"}}}) +
                                 "\n[[package]]\nname = \"util\"\nversion = \"0.3.0\"\nsource = \"git+https://example.com/util#0123456789abcdef0123456789abcdef01234567\"\n");
    auto r = run({"tool"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"util 0.3.0", "tool/Cargo.lock", "git dependencies aren't supported"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_TRUE(requests().empty());
}

// ---- DSL-008: results of the Rust rules (RUST-002 rule 4, RUST-003 rule 3)
// and params that take workspace paths only (rule 36)

// DSL-008-S51, rust.executable: rule.rust.executable provides cache, the
// directory of the crates; a later use line reads out.cache through a path
// param, after the rust.crates job.
TEST_F(RustTest, DSL008_S51_RustExecutableCacheFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("rules/read.rules", std::string("host jolttest\n\n") + readRules);
    withSerde();
    write("tool/jolt.build", "task tool {\n  out = use rule.rust.executable\n  use rule.test.read { input = out.cache }\n}\n");
    auto r = run({"tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "tool@linux-amd64";
    auto crates = DeclaredJobs(r, inst, "rust.crates"), read = DeclaredJobs(r, inst, "job");
    ASSERT_EQ(crates.size(), 1u);
    ASSERT_EQ(read.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*read[0], *crates[0]));
    EXPECT_TRUE(RanBefore(r, inst + " rust.crates", inst + " job")) << printed;
    EXPECT_EQ(ReadFile(out("tool/seen/seen")), "seen\n");
}

// DSL-008-S51, rust.test: rule.rust.test provides report, the merged JUnit
// report, and cache; a later use line reads out.report, after the
// rust.report job.
TEST_F(RustTest, DSL008_S51_RustTestReportFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("rules/read.rules", std::string("host jolttest\n\n") + readRules);
    testWorkspace();
    write("jolt.build", "task tool.test {\n  out = use rule.rust.test { workspace = \"tool\" }\n  use rule.test.copy { file = out.report }\n"
                        "  use rule.test.read { input = out.cache }\n}\n");
    auto r = run({"tool.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "tool.test@linux-amd64";
    auto report = DeclaredJobs(r, inst, "rust.report"), crates = DeclaredJobs(r, inst, "rust.crates"), jobs = DeclaredJobs(r, inst, "job");
    ASSERT_EQ(report.size(), 1u);
    ASSERT_EQ(crates.size(), 1u);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_TRUE(ReadsOutputOf(*jobs[0], *report[0]));
    EXPECT_TRUE(ReadsOutputOf(*jobs[1], *crates[0]));
    EXPECT_TRUE(RanBefore(r, inst + " rust.report", inst + " job copy")) << printed;
    const std::string xml = ReadFile(out("tool.test/report/tool.test.xml"));
    ASSERT_NE(xml.find("store::tests::put"), std::string::npos) << printed;
    EXPECT_EQ(ReadFile(out("tool.test/copied/copy")), xml);
}

// DSL-008 rule 36 (S61 for rust): workspace names the root of a Cargo
// workspace and takes workspace paths only.
TEST_F(RustTest, DSL008_S61_APathAJobProducesIsAnErrorForWorkspace) {
    for (const std::string rule : {"rust.executable", "rust.test"}) {
        SCOPED_TRACE(rule);
        write("tool/jolt.build", "task tool {\n  src = use rule.http.get\n  use rule." + rule + " { workspace = src.dir }\n  http.url    = \"https://files.example/tool.tar.gz\"\n" +
                                     "  http.sha256 = \"" + std::string(64, 'a') + "\"\n}\n");
        auto r = run({"tool"});
        EXPECT_NE(r.exit_code, 0);
        std::string e = errors(r);
        for (const std::string& s : {"rule." + rule, std::string("\"workspace\" (rust.workspace)"), std::string("tool/jolt.build:3:"),
                                     std::string("workspace paths only")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        EXPECT_TRUE(ran(r).empty()) << printed;
    }
}

// ---- COVERAGE-001: Rust tests in a coverage configuration

namespace {

// The index's row of a file of a coverage report: lines, functions and
// branches, each as covered, total and percentage (COVERAGE-001 rule 12).
std::vector<std::string> coverageRow(const std::string& index, const std::string& file) {
    std::regex re("<a href=\"files/" + std::regex_replace(file, std::regex(R"([.])"), R"(\.)") + R"(\.html">[^<]*</a></td>(.*?)</tr>)");
    std::smatch m;
    if (!std::regex_search(index, m, re)) return {};
    std::vector<std::string> cells;
    std::string row = m[1];
    std::regex cell(R"(<td(?: class="pct [a-z]+")?>([^<]*)</td>)");
    for (auto it = std::sregex_iterator(row.begin(), row.end(), cell); it != std::sregex_iterator(); ++it) cells.push_back((*it)[1]);
    return cells;
}

// PATH with dir in front, and without the directories that hold a rustc.
struct RustOnPath {
    std::string old;
    explicit RustOnPath(const std::string& dir) : old(gopp::os::Getenv("PATH").view()) {
        std::string path = dir;
        std::size_t k = 0;
        while (k <= old.size()) {
            std::size_t c = old.find(':', k);
            std::string d = old.substr(k, c == std::string::npos ? std::string::npos : c - k);
            if (!d.empty() && !IsRegular(Join(d, "rustc"))) path += ":" + d;
            if (c == std::string::npos) break;
            k = c + 1;
        }
        gopp::os::Setenv("PATH", path);
    }
    ~RustOnPath() { gopp::os::Setenv("PATH", old); }
};

}  // namespace

class RustCoverageTest : public RustTest {
protected:
    void SetUp() override {
        RustTest::SetUp();
        if (IsSkipped()) return;
        // linux-amd64-cov: linux-amd64 with the preset coverage.
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n" + std::string(gnuDef.empty() ? "" : "  host_toolchain = \"gnu\"\n") +
                                    "  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"" +
                                    cxx + "\", \"rust\"]\n}\n\nconfig linux-amd64-cov {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"" + cxx +
                                    "\", \"rust\"]\n  use preset.coverage\n}\n");
        write("rules/toolchains.rules", gnuDef.empty() ? std::string("# none\n") : gnuDef);
        // The Cargo workspace of COVERAGE-001-S07: the package parser, which
        // uses serde from crates.io, and whose tests call double but not
        // unused.
        write("jolt.build", "preset coverage {\n  rust.coverage = true\n}\n\ntask rust.tests {\n  param parallel: bool = false\n"
                            "  use rule.rust.test {\n    workspace = \"tool\"\n    parallel  = parallel\n  }\n}\n");
        Remove(Join(ws, "tool/jolt.build"));
        Remove(Join(ws, "tool/src/main.rs"));
        write("tool/Cargo.toml", "[workspace]\nmembers = [\"parser\"]\nresolver = \"2\"\n");
        write("tool/Cargo.lock", cargoLock({{"parser", "0.1.0", "", {"serde"}}, {"serde", "1.0.210", hexSha256(serdeCrate), {}}}));
        write("tool/parser/Cargo.toml", "[package]\nname = \"parser\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n[dependencies]\nserde = \"1.0\"\n");
        write("tool/parser/src/lib.rs", "/// Doubles x.\n///\n/// ```\n/// assert_eq!(parser::double(2), 4);\n/// ```\npub fn double(x: i32) -> i32 {\n"
                                        "    let _ = serde::greeting();\n    x * 2\n}\n\npub fn unused(x: i32) -> i32 {\n    if x > 0 { x } else { -x }\n}\n\n"
                                        "#[cfg(test)]\nmod tests {\n    #[test]\n    fn double() {\n        assert_eq!(super::double(2), 4);\n    }\n}\n");
    }
    std::string covOut(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-cov", rel); }
};

TEST_F(RustCoverageTest, COVERAGE001_S07_RustTestsAreInstrumentedAndMeasuredWithTheToolchainsLlvmTools) {
    auto r = run({"rust.tests@linux-amd64-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "rust.test");
    EXPECT_NE(cmd.find("--coverage=${out}/rust.test/all.cov\n"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("--profdata=${rust.llvm_profdata}\n"), std::string::npos) << cmd;
    const std::string index = ReadFile(covOut("rust.tests/coverage/html/index.html"));
    auto lib = coverageRow(index, "tool/parser/src/lib.rs");
    ASSERT_EQ(lib.size(), 9u) << index;
    // double and the test ran, unused didn't; no branches.
    EXPECT_EQ(lib[3], "2");
    EXPECT_EQ(lib[4], "3");
    for (std::size_t k = 6; k < 9; ++k) EXPECT_EQ(lib[k], "–");
    // No file of serde, the standard library or the output directory.
    EXPECT_EQ(index.find("serde"), std::string::npos) << index;
    EXPECT_EQ(index.find("library/"), std::string::npos) << index;
    EXPECT_EQ(index.find("<a href=\"files/"), index.rfind("<a href=\"files/")) << "one file only\n" << index;
    const std::string page = ReadFile(covOut("rust.tests/coverage/html/files/tool/parser/src/lib.rs.html"));
    EXPECT_NE(page.find("<tr class=\"miss\"><td>parser::unused</td><td><a href=\"#L11\">11</a></td><td>0</td></tr>"), std::string::npos) << page;
    EXPECT_NE(page.find("<tr><td>parser::double</td><td><a href=\"#L6\">6</a></td><td>1</td></tr>"), std::string::npos) << page;
    // The test report holds the doc test, which isn't measured.
    EXPECT_NE(ReadFile(covOut("rust.tests/report/rust.tests.xml")).find("double"), std::string::npos);
}

TEST_F(RustCoverageTest, COVERAGE001_S07_WithParallelThePackagesJobsAreMerged) {
    auto r = run({"rust.tests:parallel=true@linux-amd64-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string dir;
    for (const auto& n : ReadDirNames(Join(ws, ".jolt/out/linux-amd64-cov"))) {
        if (n.starts_with("rust.tests")) dir = n;
    }
    ASSERT_FALSE(dir.empty());
    auto lib = coverageRow(ReadFile(covOut(dir + "/coverage/html/index.html")), "tool/parser/src/lib.rs");
    ASSERT_EQ(lib.size(), 9u);
    EXPECT_EQ(lib[3], "2");
}

TEST_F(RustCoverageTest, COVERAGE001_S15_ARustToolchainWithoutLlvmToolsIsAnEvaluationError) {
    RustOnPath path(jolt::testing::FakeRustToolchain(Join(base, "fake-rust"), {"x86_64-unknown-linux-gnu"}));
    auto r = run({"rust.tests@linux-amd64-cov"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"the rust toolchain \"rust\"", "llvm-profdata", "llvm-cov", "llvm-tools"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(ranOne(r, " rust.test")) << printed;
}
