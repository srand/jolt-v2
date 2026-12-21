// A real SDK for the tests of a toolchain from a task whose programs run
// (DSL-034): the Nix shell's gcc 16, binutils, musl and googletest laid out
// in a directory that a toolchain task's rule.tree publishes. Its programs
// name a dynamic loader that no machine has, /lib/ld-sdk.so.1, which is in
// its sysroot, and link libstdc++.so.6 and libgcc_s.so.1 of <triple>/lib
// and the SDK's own libgreet.so (sysroot/usr/lib) or libhello.so
// (opt/hello/lib, which its driver doesn't report), none of which the
// machine's loader finds.
#pragma once

#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

namespace jolt::testing::gccsdk {

// The workspace that builds the SDK's own shared libraries, with the
// machine's gcc: C libraries, which need nothing but the C library.
inline const char* vendorWorkspace = R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

inline const char* vendorBuild = R"(task greet {
  use rule.cxx.library
  cxx.shared  = true
  cxx.sources = ["greet.c"]
}

task hello {
  use rule.cxx.library
  cxx.shared  = true
  cxx.sources = ["hello.c"]
}
)";

// The tests of greet.tests; extra goes after them.
inline std::string testsSource(const std::string& library, const std::string& extra = "") {
    return "#include <gtest/gtest.h>\n#include <cstdlib>\n#include <string>\n#include <spawn.h>\n#include <sys/wait.h>\n#include <unistd.h>\n"
           "extern \"C\" {\n#include \"" +
           library + ".h\"\n}\nextern char** environ;\nstatic std::string argv0;\n"
                     "TEST(Sdk, CallsTheSdksLibrary) { EXPECT_STREQ(" +
           library + "(), \"" + library +
           " from the sdk\"); }\n"
           "TEST(Sdk, SeesItsOwnPathAsItsFirstArgument) { EXPECT_TRUE(argv0.ends_with(\"/" +
           library +
           ".tests\")) << argv0; }\n"
           "TEST(Sdk, IsStartedByTheSdksLoader) {\n  char buf[4096];\n  ssize_t n = readlink(\"/proc/self/exe\", buf, sizeof buf);\n"
           "  std::string exe(buf, n > 0 ? static_cast<std::size_t>(n) : 0);\n  EXPECT_TRUE(exe.ends_with(\"/sysroot/lib/ld-sdk.so.1\")) << exe;\n}\n"
           // The job's environment is as the SDK exports it: the libraries
           // of the SDK's own programs, and no directory that DSL-034 adds.
           "TEST(Sdk, HasTheLdLibraryPathTheSdkExports) {\n  const char* path = std::getenv(\"LD_LIBRARY_PATH\");\n  ASSERT_NE(path, nullptr);\n"
           "  EXPECT_TRUE(std::string(path).ends_with(\"/tree/hostlib\")) << path;\n  EXPECT_EQ(std::string(path).find(':'), std::string::npos) << path;\n}\n" +
           extra +
           "int main(int argc, char** argv) {\n  argv0 = argv[0];\n  ::testing::InitGoogleTest(&argc, argv);\n  return RUN_ALL_TESTS();\n}\n";
}

// A test that runs the host program sh, which exits with 7.
inline const char* runsSh = "TEST(Sdk, RunsAHostProgram) {\n  char sh[] = \"sh\", c[] = \"-c\", script[] = \"exit 7\";\n  char* args[] = {sh, c, script, nullptr};\n"
                     "  pid_t pid = 0;\n  ASSERT_EQ(posix_spawnp(&pid, \"sh\", nullptr, nullptr, args, environ), 0);\n  int status = 0;\n"
                     "  ASSERT_EQ(waitpid(pid, &status, 0), pid);\n  ASSERT_TRUE(WIFEXITED(status));\n  EXPECT_EQ(WEXITSTATUS(status), 7);\n}\n";

// A file or directory of the Nix store, copied as files: links are
// followed, and the copies can be written, so that the tree can be
// removed.
inline bool copy(const std::string& from, const std::string& to) {
    const std::string src = Canonical(from);
    if (src.empty()) return false;
    if (IsDir(src)) {
        MkdirAll(to);
        for (const auto& name : ReadDirNames(src)) {
            if (!copy(Join(src, name), Join(to, name))) return false;
        }
        return true;
    }
    MkdirAll(Dir(to));
    if (!CopyFile(src, to)) return false;
    Chmod(to, Perm(to) | 0200);
    return true;
}

// The first word of a file of the gcc wrapper's nix-support.
inline std::string support(const std::string& wrapper, const std::string& name) {
    std::istringstream in(ReadFile(Join(wrapper, "nix-support", name)));
    std::string word;
    in >> word;
    return word;
}

// The directory an option of a Nix variable names, attached to the
// option (-L<dir>) or after it (-isystem <dir>), that holds a file.
inline std::string flagged(const char* variable, const std::string& option, bool attached, const std::string& holding) {
    std::istringstream in(std::string(gopp::os::Getenv(variable).view()));
    std::string last;
    for (std::string word; in >> word; last = word) {
        std::string dir;
        if (attached && word.starts_with(option)) dir = word.substr(option.size());
        if (!attached && last == option) dir = word;
        if (!dir.empty() && Exists(Join(dir, holding))) return dir;
    }
    return {};
}

// Lays out the SDK in tree, with the SDK's own libraries, which a build
// with the machine's gcc in the workspace vendor and the local cache
// cache makes first. unavailable says why there is no SDK, if the machine
// has nothing to lay it out from.
inline void LayOut(const std::string& tree, const std::string& vendor, const std::string& cache, std::string& unavailable) {
    using namespace jolt::engine;
    auto gcc = OnPath("gcc");
    const std::string wrapper = gcc ? Dir(Dir(Canonical(*gcc))) : std::string();
    const std::string cc = wrapper.empty() ? std::string() : support(wrapper, "orig-cc");
    const std::string libc = wrapper.empty() ? std::string() : support(wrapper, "orig-libc");
    const std::string libcDev = wrapper.empty() ? std::string() : support(wrapper, "orig-libc-dev");
    const std::string bintoolsWrapper = wrapper.empty() ? std::string() : support(wrapper, "propagated-build-inputs");
    const std::string bintools = bintoolsWrapper.empty() ? std::string() : support(bintoolsWrapper, "orig-bintools");
    const std::string gtestLib = flagged("NIX_LDFLAGS", "-L", true, "libgtest.a");
    const std::string gtestInclude = flagged("NIX_CFLAGS_COMPILE", "-isystem", false, "gtest/gtest.h");
    if (cc.empty() || libc.empty() || libcDev.empty() || bintools.empty() || gtestLib.empty() || gtestInclude.empty()) {
        unavailable = "no Nix gcc wrapper on PATH with googletest in NIX_LDFLAGS and NIX_CFLAGS_COMPILE, which the SDK is laid out from: run the "
                      "tests in nix-shell (shell.nix)";
        return;
    }
    auto triples = ReadDirNames(Join(cc, "lib/gcc"));
    ASSERT_EQ(triples.size(), 1u) << cc;
    const std::string triple = triples[0];
    auto versions = ReadDirNames(Join(cc, "lib/gcc", triple));
    ASSERT_EQ(versions.size(), 1u) << cc;
    const std::string version = versions[0];
    if (!Exists(Join(libc, "lib/ld-musl-x86_64.so.1"))) {
        unavailable = "the Nix shell's C library isn't musl for x86_64, which the SDK is laid out from";
        return;
    }

    // The SDK's own libraries.
    WriteFile(Join(vendor, "jolt.workspace"), vendorWorkspace);
    WriteFile(Join(vendor, "jolt.build"), vendorBuild);
    WriteFile(Join(vendor, "greet.c"), "const char* greet(void) { return \"greet from the sdk\"; }\n");
    WriteFile(Join(vendor, "hello.c"), "const char* hello(void) { return \"hello from the sdk\"; }\n");
    {
        SessionOptions o;
        o.cwd = vendor;
        o.requests = {"greet", "hello"};
        o.cache_dir = cache;
        std::string out;
        o.print = [&](const std::string& s) { out += s; };
        SessionResult r = RunSession(o);
        std::string errors;
        for (const auto& e : r.errors) errors += e + "\n";
        ASSERT_EQ(r.exit_code, 0) << errors << out;
    }
    auto built = [&](const std::string& name) {
        for (const auto& rel : WalkTree(Join(vendor, ".jolt/out"))) {
            if (rel.ends_with("/" + name)) return Join(vendor, ".jolt/out", rel);
        }
        return std::string();
    };

    // bin, libexec, lib/gcc and include: the drivers, the C++ compiler,
    // the linker and assembler, gcc's own files and the headers of
    // libstdc++, the C library and googletest.
    const std::string libexec = Join("libexec/gcc", triple, version);
    ASSERT_TRUE(copy(Join(cc, "bin", triple + "-gcc"), Join(tree, "bin/gcc")));
    ASSERT_TRUE(copy(Join(cc, "bin", triple + "-g++"), Join(tree, "bin/g++")));
    // objcopy, which splits debug information when the export names it (CXX-015).
    for (const char* p : {"ar", "as", "ld", "objcopy"}) ASSERT_TRUE(copy(Join(bintools, "bin", p), Join(tree, "bin", p))) << p;
    for (const char* p : {"cc1plus", "collect2", "lto-wrapper", "liblto_plugin.so"}) {
        ASSERT_TRUE(copy(Join(cc, libexec, p), Join(tree, libexec, p))) << p;
    }
    // The C compiler, which Meson's g++ runs on its standard input to ask
    // for the predefined macros (DSL-040).
    ASSERT_TRUE(copy(Join(cc, libexec, "cc1"), Join(tree, libexec, "cc1")));
    ASSERT_TRUE(copy(Join(cc, "lib/gcc"), Join(tree, "lib/gcc")));
    ASSERT_TRUE(copy(Join(cc, "include/c++"), Join(tree, "include/c++")));
    ASSERT_TRUE(copy(Join(libcDev, "include"), Join(tree, "include")));
    ASSERT_TRUE(copy(Join(gtestInclude, "gtest"), Join(tree, "include/gtest")));
    WriteFile(Join(tree, "include/greet.h"), "const char* greet(void);\n");
    WriteFile(Join(tree, "include/hello.h"), "const char* hello(void);\n");
    // hostlib: the shared libraries the SDK's own programs need, which
    // the SDK exports as LD_LIBRARY_PATH for them, as an SDK's
    // environment script does. None of them is a library of the
    // programs it builds.
    for (const std::string& p : {Join(libexec, "cc1plus"), Join(libexec, "cc1"), std::string("bin/ld"), std::string("bin/as"), std::string("bin/ar"), std::string("bin/objcopy")}) {
        for (const auto& lib : jolt::ident::SharedLibraries(Join(tree, p))) {
            const std::string name = lib.substr(lib.rfind('/') + 1);
            if (name.starts_with("ld-") || name.starts_with("libc.")) continue;
            ASSERT_TRUE(copy(lib, Join(tree, "hostlib", name))) << lib;
        }
    }
    // <triple>/lib: gcc's run-time libraries, libstdc++.so.6 and
    // libgcc_s.so.1 among them, which its driver searches, and
    // googletest.
    std::string gccLib;
    for (const auto& name : ReadDirNames(Dir(cc))) {
        // The lib output of the same gcc, beside it in the store.
        if (name.ends_with("-lib") && Exists(Join(Dir(cc), name, "lib/libstdc++.so.6")) && name.find(version) != std::string::npos) {
            gccLib = Join(Dir(cc), name, "lib");
        }
    }
    if (gccLib.empty()) {
        unavailable = "the Nix store has no lib output of gcc " + version + " with libstdc++.so.6, which the SDK is laid out from";
        return;
    }
    ASSERT_TRUE(copy(gccLib, Join(tree, triple, "lib")));
    for (const auto& name : ReadDirNames(Join(cc, "lib"))) {
        if (!name.ends_with(".a")) continue;
        ASSERT_TRUE(copy(Join(cc, "lib", name), Join(tree, triple, "lib", name))) << name;
    }
    ASSERT_TRUE(copy(Join(gtestLib, "libgtest.a"), Join(tree, triple, "lib/libgtest.a")));
    // The sysroot: the C library and its start files, the SDK's loader
    // under the name its programs ask for, and libgreet.so.
    for (const auto& name : ReadDirNames(Join(libc, "lib"))) ASSERT_TRUE(copy(Join(libc, "lib", name), Join(tree, "sysroot/usr/lib", name))) << name;
    ASSERT_TRUE(copy(Join(libc, "lib/ld-musl-x86_64.so.1"), Join(tree, "sysroot/lib/ld-sdk.so.1")));
    ASSERT_FALSE(built("libgreet.so").empty());
    ASSERT_FALSE(built("libhello.so").empty());
    ASSERT_TRUE(copy(built("libgreet.so"), Join(tree, "sysroot/usr/lib/libgreet.so")));
    // libhello.so is in a directory the driver doesn't report, which
    // the link searches (-L in specs).
    ASSERT_TRUE(copy(built("libhello.so"), Join(tree, "opt/hello/lib/libhello.so")));
    // gcc's specs: the sysroot's libraries, those of <triple>/lib that
    // libstdc++.so needs, opt/hello/lib, and the SDK's loader.
    WriteFile(Join(tree, "lib/gcc", triple, version, "specs"),
              "*startfile_prefix_spec:\n/usr/lib/\n\n*link:\n+ -rpath-link=%R/../" + triple +
                  "/lib -L%R/../opt/hello/lib -dynamic-linker /lib/ld-sdk.so.1\n\n");
}

// The toolchain task, whose export toolchain also names libpaths as
// its runtime_libpaths, if it isn't empty, and its objcopy, if objcopy
// (CXX-015).
inline std::string sdkBuild(const std::string& libpaths = "", bool objcopy = false) {
    std::vector<std::pair<std::string, std::string>> fields = {
        {"kind", "\"gcc\""}, {"cc", "\"tree/bin/gcc\""}, {"cxx", "\"tree/bin/g++\""}, {"ar", "\"tree/bin/ar\""}, {"sysroot", "\"tree/sysroot\""}};
    if (!libpaths.empty()) fields.emplace_back("runtime_libpaths", "[\"" + libpaths + "\"]");
    if (objcopy) fields.emplace_back("objcopy", "\"tree/bin/objcopy\"");
    std::size_t width = 0;
    for (const auto& [k, v] : fields) width = std::max(width, k.size());
    std::string text = "task gcc_sdk {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n";
    for (const auto& [k, v] : fields) text += "    " + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
    return text + "  }\n  export env {\n    LD_LIBRARY_PATH += [\"${root}/tree/hostlib\"]\n  }\n}\n";
}

// <library>.tests, a googletest program that links the SDK's library,
// and unittests, which runs it with what its use block has.
inline std::string appBuild(const std::string& library, const std::string& use) {
    return "task " + library + ".tests {\n  use rule.cxx.executable\n  cxx.sources = [\"tests.cpp\"]\n  cxx.libs    = [\"gtest\", \"" + library +
           "\", \"gcc_s\"]\n}\n\ntask unittests {\n  requires = [" + library + ".tests]\n  use rule.googletest.run" +
           (use.empty() ? std::string() : " { " + use + " }") + "\n}\n";
}

// The configuration linux-amd64-sdk, which names the toolchain sdk that
// the task gcc_sdk provides (DSL-016, DSL-023).
inline const char* configText = R"(config linux-amd64-sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "sdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

}  // namespace jolt::testing::gccsdk
