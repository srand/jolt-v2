// The Windows sandbox's decisions (src/sandbox/windows_plan.hpp, ADR-0008
// "Windows (partial)"), tested on every OS: the AppContainer profile's
// name, the ACL grants of a job, its environment (SANDBOX-001 rule 9,
// SANDBOX-002 rule 14), its CPU affinity and where its program is. What
// only Windows itself can show (the AppContainer, its denials, the job
// object's limits) is in sandbox_test.cpp, which skips without a sandbox.
#include "sandbox/sandbox.hpp"
#include "sandbox/windows_plan.hpp"
#include "sandbox/windows_session.hpp"

#include <gtest/gtest.h>

#include <cctype>

#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>

using namespace jolt::sandbox;
namespace win = jolt::sandbox::win;

namespace {

std::vector<win::Grant> grantsOf(const Spec& s) {
    auto g = win::Grants(s);
    EXPECT_TRUE(std::holds_alternative<std::vector<win::Grant>>(g)) << std::get<std::string>(g);
    if (auto* v = std::get_if<std::vector<win::Grant>>(&g)) return *v;
    return {};
}

std::string valueOf(const std::vector<std::pair<std::string, std::string>>& env, const std::string& name) {
    for (const auto& [k, v] : env) {
        if (k == name) return v;
    }
    return "<unset>";
}

}  // namespace

// ---- the AppContainer profile (ADR-0008): one per command, leftovers deleted

TEST(SANDBOX001, WindowsProfileNamesTellTheProcessThatMadeThem) {
    const std::string name = win::ProfileName(4242, 7, 0x0123456789abcdefULL);
    EXPECT_EQ(name, "jolt.4242.7.0123456789abcdef");
    EXPECT_LE(name.size(), 64u);  // CreateAppContainerProfile's limit
    EXPECT_LE(win::ProfileName(2147483647, ~0ULL, ~0ULL).size(), 64u);
    EXPECT_EQ(win::ProfileProcess(name), 4242);
    // Others' profiles, and names that only look like Jolt's, aren't Jolt's.
    for (const char* other : {"Microsoft.WindowsCalculator_8wekyb3d8bbwe", "jolt", "jolt.", "jolt.x.1.ab", "jolt.12", "jolt.12.3",
                              "jolt.12.3.", "jolt.12.x.ab", "jolt.12.3.xyz", "jolt.0.1.ab", "jolt.-3.1.ab"}) {
        EXPECT_FALSE(win::ProfileProcess(other)) << other;
    }
}

// ---- what the job's AppContainer may read and write (SANDBOX-001 rules 2, 4, 17)

TEST(SANDBOX001, WindowsGrantsReadMountsReadAndItsOwnDirectoriesWrite) {
    Spec s;
    s.mounts = {{"C:\\ws\\src\\a.c", false}, {"C:\\cache\\jobs\\j\\deps", false}, {"C:\\cache\\jobs\\j\\out", true}};
    s.tmp = "C:\\cache\\jobs\\j\\tmp";
    s.home = "C:\\cache\\jobs\\j\\home";
    s.cwd = "C:\\ws\\src";
    const std::vector<win::Grant> want = {
        {"C:\\ws\\src\\a.c", win::Access::read},
        {"C:\\cache\\jobs\\j\\deps", win::Access::read},
        {"C:\\cache\\jobs\\j\\out", win::Access::write},
        {"C:\\cache\\jobs\\j\\tmp", win::Access::write},
        {"C:\\cache\\jobs\\j\\home", win::Access::write},
        // Its working directory: entered, not listed (a file's grant
        // covers no directory).
        {"C:\\ws\\src", win::Access::enter},
    };
    EXPECT_EQ(grantsOf(s), want);
}

TEST(SANDBOX001, WindowsGrantsEachPathOnceWithItsStrongestAccess) {
    Spec s;
    // The same path by another case and separator: one path on Windows.
    s.mounts = {{"C:\\t\\bin", false}, {"c:/T/BIN/", true}, {"C:\\t\\bin", false}};
    s.tmp = "C:\\j\\tmp";
    s.home = "C:\\j\\home";
    // A working directory below a granted directory needs no grant of its own.
    s.cwd = "C:\\t\\bin\\sub";
    const std::vector<win::Grant> want = {
        {"C:\\t\\bin", win::Access::write},
        {"C:\\j\\tmp", win::Access::write},
        {"C:\\j\\home", win::Access::write},
    };
    EXPECT_EQ(grantsOf(s), want);
    // C:\t\binary isn't below C:\t\bin.
    s.cwd = "C:\\t\\binary";
    EXPECT_EQ(grantsOf(s).back(), (win::Grant{"C:\\t\\binary", win::Access::enter}));
}

TEST(SANDBOX001, WindowsLetsAJobSeeTheDirectoriesAboveWhatItReads) {
    // As on Linux: gcc drops an include directory that it can't see.
    Spec s;
    s.watched = {"C:/ws", "C:/Users/u/.cache/jolt", "C:/Users/u"};
    s.mounts = {{"C:/ws/lib/include/lib/lib.h", false}, {"C:/ws/lib/include/lib/more.h", false}, {"C:/tools/gcc", false},
                {"C:/Users/u/.cache/jolt/jobs/j/out", true}};
    s.tmp = "C:/Users/u/.cache/jolt/jobs/j/tmp";
    s.home = "C:/Users/u/.cache/jolt/jobs/j/home";
    s.cwd = "C:/ws/lib";
    const std::vector<win::Grant> want = {
        {"C:/ws/lib/include/lib/lib.h", win::Access::read},
        {"C:/ws/lib/include/lib/more.h", win::Access::read},
        {"C:/tools/gcc", win::Access::read},
        {"C:/Users/u/.cache/jolt/jobs/j/out", win::Access::write},
        {"C:/Users/u/.cache/jolt/jobs/j/tmp", win::Access::write},
        {"C:/Users/u/.cache/jolt/jobs/j/home", win::Access::write},
        {"C:/ws/lib", win::Access::enter},
        // Each once, none above a watched directory, none above the
        // toolchain, which lies in none.
        {"C:/ws/lib/include/lib", win::Access::enter},
        {"C:/ws/lib/include", win::Access::enter},
        {"C:/ws", win::Access::enter},
        {"C:/Users/u/.cache/jolt/jobs/j", win::Access::enter},
        {"C:/Users/u/.cache/jolt/jobs", win::Access::enter},
        {"C:/Users/u/.cache/jolt", win::Access::enter},
        {"C:/Users/u/.cache", win::Access::enter},
        {"C:/Users/u", win::Access::enter},
    };
    EXPECT_EQ(grantsOf(s), want);
}

TEST(SANDBOX001, WindowsShowsEveryPathAtItsOwn) {
    // SANDBOX-001 rule 18's exception: no fixed paths on Windows.
    Spec s;
    s.mounts = {{"C:\\cache\\jobs\\j\\deps", false, "C:\\jolt\\deps"}};
    auto g = win::Grants(s);
    ASSERT_TRUE(std::holds_alternative<std::string>(g));
    EXPECT_NE(std::get<std::string>(g).find("C:\\jolt\\deps"), std::string::npos) << std::get<std::string>(g);
    s.mounts = {{"C:\\cache\\jobs\\j\\deps", false, "C:\\cache\\jobs\\j\\deps"}};
    s.tmp = "C:\\j\\tmp";
    s.tmp_at = "/jolt/tmp";
    EXPECT_TRUE(std::holds_alternative<std::string>(win::Grants(s)));
}

// ---- its environment (SANDBOX-001 rule 9, SANDBOX-002 rule 14)

TEST(SANDBOX001, AJobsEnvironmentOnWindowsAndElsewhere) {
    auto w = JobEnvironmentOf(true, "C:\\tc\\bin;C:\\host", "C:\\j\\home", "C:\\j\\tmp", "C:\\Windows");
    std::set<std::string> names;
    for (const auto& [k, v] : w) names.insert(k);
    EXPECT_EQ(names, (std::set<std::string>{"PATH", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "PYTHONDONTWRITEBYTECODE", "SystemRoot"}));
    EXPECT_EQ(valueOf(w, "USERPROFILE"), "C:\\j\\home");
    EXPECT_EQ(valueOf(w, "TEMP"), "C:\\j\\tmp");
    EXPECT_EQ(valueOf(w, "TMP"), "C:\\j\\tmp");
    EXPECT_EQ(valueOf(w, "SystemRoot"), "C:\\Windows");
    EXPECT_EQ(valueOf(w, "PATH"), "C:\\tc\\bin;C:\\host");
    // Linux and macOS: HOME, USER and LOGNAME, no SystemRoot.
    auto l = JobEnvironmentOf(false, "/tc/bin", "/jolt/home", "/jolt/tmp", "C:\\Windows");
    names.clear();
    for (const auto& [k, v] : l) names.insert(k);
    EXPECT_EQ(names, (std::set<std::string>{"PATH", "HOME", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "PYTHONDONTWRITEBYTECODE", "USER", "LOGNAME"}));
    EXPECT_EQ(valueOf(l, "USER"), "jolt");
    EXPECT_EQ(valueOf(l, "LANG"), "C.UTF-8");
    EXPECT_EQ(valueOf(l, "TZ"), "UTC");
}

TEST(DSL015, WindowsCmdIsStartedByAPathWithBackslashes) {
    // cmd.exe takes the first '/' on its command line for an option's.
    EXPECT_EQ(win::NameOfItself("C:/Windows/System32/cmd.exe"), "C:\\Windows\\System32\\cmd.exe");
    EXPECT_EQ(win::NameOfItself("C:/Windows/System32/CMD.EXE"), "C:\\Windows\\System32\\CMD.EXE");
    EXPECT_EQ(win::NameOfItself("cmd"), "cmd");
    EXPECT_EQ(win::NameOfItself("C:/mingw64/bin/g++.exe"), "C:/mingw64/bin/g++.exe");
}

// Below the workspace, a job may list the directories that hold what it
// reads, not only enter them (SANDBOX-001 rule 15).
TEST(SANDBOX001, WindowsADirectoryOfTheWorkspaceThatHoldsAnInputCanBeListed) {
    Spec s;
    s.mounts = {{"C:/u/ws/app/src/a.go", false}};
    s.watched = {"C:/u"};
    s.listed = {"C:/u/ws"};
    EXPECT_EQ(grantsOf(s), (std::vector<win::Grant>{{"C:/u/ws/app/src/a.go", win::Access::read},
                                                    {"C:/u/ws/app/src", win::Access::list},
                                                    {"C:/u/ws/app", win::Access::list},
                                                    {"C:/u/ws", win::Access::list},
                                                    {"C:/u", win::Access::enter}}));
}

// A job whose tools resolve paths lists the directory of what it reads and
// sees each one above it, but not the drive's root, whose permissions are an
// administrator's to change (SANDBOX-001 rule 20).
TEST(SANDBOX001, WindowsAToolSeesTheDirectoriesBelowTheDrivesRoot) {
    Spec s;
    s.mounts = {{"C:/tools/node/node.exe", false}};
    s.resolves_paths = true;
    EXPECT_EQ(grantsOf(s), (std::vector<win::Grant>{{"C:/tools/node/node.exe", win::Access::read},
                                                    {"C:/tools/node", win::Access::list},
                                                    {"C:/tools", win::Access::see}}));
    // cmd.exe lists a directory of PATH to find a program in it.
    s.env = {{"Path", "C:\\tools;C:\\other"}};
    EXPECT_EQ(grantsOf(s).at(2), (win::Grant{"C:/tools", win::Access::list}));
    s.resolves_paths = false;
    EXPECT_EQ(grantsOf(s).size(), 1u);
}

// A toolchain whose permissions the user can't change is one that an
// administrator makes readable once, as a whole (SANDBOX-001 rule 2).
TEST(SANDBOX001, WindowsAToolchainAnAdministratorInstalledIsMadeReadableOnce) {
    auto none = [](const std::string&) { return false; };
    EXPECT_EQ(win::ReadableOnce("C:/mingw64/bin/ar.exe", none), "C:/mingw64");
    EXPECT_EQ(win::ReadableOnce("C:/tool.exe", none), "C:/tool.exe");
    auto programs = [](const std::string& p) { return p == "C:/Program Files"; };
    EXPECT_EQ(win::ReadableOnce("C:/Program Files/node/node.exe", programs), "C:/Program Files/node");
    auto all = [](const std::string&) { return true; };  // but the file itself
    EXPECT_EQ(win::ReadableOnce("C:/Program Files/node/node.exe", all), "C:/Program Files/node/node.exe");
    EXPECT_NE(win::ReadableOnceHint("C:/mingw64").find("icacls \"C:\\mingw64\" /grant \"*S-1-15-2-1:(OI)(CI)(RX)\""), std::string::npos);
}

// What the helper of a job's logon session is asked arrives as it was sent
// (SANDBOX-002 rule 15), empty words among it.
TEST(SANDBOX002, WindowsASessionsHelperReadsWhatItIsAsked) {
    win::StartRequest r;
    r.program = "C:/Program Files/go/go.exe";
    r.cwd = "C:/ws";
    r.drive = "C:/ws/.jolt/stage";
    r.sid = "S-1-15-2-1";
    r.network = true;
    r.job = 12;
    r.out = 0xffffffffffULL;
    r.err = 16;
    r.args = {"go", "", "build"};
    r.env = {"A=1", "B="};
    const std::string frame = win::Frame(win::StartFields(r));
    const std::size_t size = static_cast<unsigned char>(frame[0]) + 256u * static_cast<unsigned char>(frame[1]);
    ASSERT_EQ(frame.size(), size + 4);
    auto got = win::ParseStart(win::Fields(std::string_view(frame).substr(4)));
    ASSERT_TRUE(got);
    EXPECT_EQ(*got, r);
    EXPECT_FALSE(win::ParseStart({"start", "x"}));
    auto more = win::StartFields(r);
    more[10] = "99";  // more arguments than there are
    EXPECT_FALSE(win::ParseStart(more));
}

// The program of a Ninja edge's command, one line on Windows (NINJA-001 rule 7).
TEST(NINJA001, WindowsACommandLinesFirstWordIsItsProgram) {
    EXPECT_EQ(win::ProgramOf("gcc -c a.c -o \"a b.o\""), "gcc");
    EXPECT_EQ(win::ProgramOf("  \"C:\\Program Files\\x\\cl.exe\" /c a.c"), "C:\\Program Files\\x\\cl.exe");
    EXPECT_EQ(win::ProgramOf("cmd.exe"), "cmd.exe");
    EXPECT_EQ(win::ProgramOf(" "), "");
}

TEST(SANDBOX002, WindowsNumberOfProcessorsIsTheNumberOfCpusGiven) {
    Spec s;
    s.env = {{"PATH", "C:\\bin"}, {"number_of_processors", "64"}};
    s.cpus = {2, 3, 5};
    auto env = win::Environment(s, 16);
    EXPECT_EQ(valueOf(env, "NUMBER_OF_PROCESSORS"), "3");
    EXPECT_EQ(valueOf(env, "number_of_processors"), "<unset>");  // the recipe's is replaced, whatever its case
    EXPECT_EQ(valueOf(env, "PATH"), "C:\\bin");
    s.cpus.clear();
    EXPECT_EQ(valueOf(win::Environment(s, 16), "NUMBER_OF_PROCESSORS"), "16");
}

TEST(SANDBOX001, WindowsLocalAppDataIsTheJobsTempDirectory) {
    // Windows starts no process in an AppContainer without it (rule 9).
    Spec s;
    s.env = {{"PATH", "C:\\bin"}, {"LocalAppData", "C:\\Users\\me"}};
    s.tmp = "C:/j/tmp";
    auto env = win::Environment(s, 4);
    EXPECT_EQ(valueOf(env, "LOCALAPPDATA"), "C:\\j\\tmp");
    EXPECT_EQ(valueOf(env, "LocalAppData"), "<unset>");  // the client's is replaced, whatever its case
    EXPECT_EQ(win::ContainerTemp(s.tmp, "jolt.1.2.ab"), "C:/j/tmp/Packages/jolt.1.2.ab/AC/Temp");
}

TEST(SANDBOX002, WindowsCpuAffinityIsTheCpusGiven) {
    EXPECT_EQ(std::get<std::uint64_t>(win::AffinityMask({})), 0u);
    EXPECT_EQ(std::get<std::uint64_t>(win::AffinityMask({0, 2, 63})), (1ULL | 4ULL | (1ULL << 63)));
    // Beyond one processor group's 64 CPUs: an error, never another CPU.
    auto beyond = win::AffinityMask({1, 64});
    ASSERT_TRUE(std::holds_alternative<std::string>(beyond));
    EXPECT_NE(std::get<std::string>(beyond).find("CPU 64"), std::string::npos);
}

// ---- its program, on the job's PATH (SANDBOX-001 rule 9)

TEST(SANDBOX001, WindowsFindsTheProgramOnTheJobsPathWithPathext) {
    // Windows's file names don't tell case apart.
    const std::set<std::string> files = {"c:\\tc\\bin\\cl.exe", "c:\\host\\make.exe", "c:\\host\\run.cmd", "c:\\tc\\bin\\tool.py"};
    auto isFile = [&](const std::string& p) {
        std::string l;
        for (char c : p) l += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return files.contains(l);
    };
    std::vector<std::pair<std::string, std::string>> env = {{"Path", "C:\\nothing;C:\\tc\\bin;;C:\\host\\"}};
    // PATHEXT's default: .COM, .EXE, .BAT and .CMD, in that order.
    EXPECT_EQ(win::FindProgram("cl", env, isFile), "C:\\tc\\bin\\cl.EXE");
    EXPECT_EQ(win::FindProgram("cl.exe", env, isFile), "C:\\tc\\bin\\cl.exe");
    EXPECT_EQ(win::FindProgram("run", env, isFile), "C:\\host\\run.CMD");
    // The job's PATHEXT, whatever the case of its name.
    env.emplace_back("PATHEXT", ".exe");
    EXPECT_EQ(win::FindProgram("make", env, isFile), "C:\\host\\make.exe");
    EXPECT_EQ(win::FindProgram("run", env, isFile), std::nullopt);
    // A name with an extension that is a file is itself.
    EXPECT_EQ(win::FindProgram("tool.py", env, isFile), "C:\\tc\\bin\\tool.py");
    // A path with a directory isn't looked up on PATH.
    EXPECT_EQ(win::FindProgram("C:\\tc\\bin\\cl", env, isFile), "C:\\tc\\bin\\cl.exe");
    EXPECT_EQ(win::FindProgram("D:\\cl", env, isFile), std::nullopt);
    // The machine's PATH isn't the job's.
    EXPECT_EQ(win::FindProgram("cmd", env, isFile), std::nullopt);
}

// What a job sees on its drive is this machine's, whose permissions count.
TEST(WindowsPlan, SANDBOX002_ADriveShowsDirectoriesOfTheMachine) {
    Spec s;
    s.drive = "C:/cache/jobs/1/drive";
    s.drive_links = {{"J:/jolt/build", "C:/cache/jobs/1/out/build"}, {"J:/jolt/src", "C:/ws/p"}, {"J:/jolt/tmp", "C:/cache/jobs/1/tmp"}};
    s.mounts = {{"C:/cache/jobs/1/out/build", true, "J:/jolt/build"}, {"C:/ws/p/a.c", false, "J:/jolt/src/a.c"}};
    s.tmp = "C:/cache/jobs/1/tmp";
    s.tmp_at = "J:/jolt/tmp";
    s.home = "C:/cache/jobs/1/home";
    s.cwd = "J:\\jolt\\build\\sub";
    EXPECT_EQ(win::OnMachine(s, "j:\\jolt\\src\\x.c"), "C:/ws/p\\x.c");
    EXPECT_EQ(win::OnMachine(s, "J:/jolt/srcs/x.c"), "J:/jolt/srcs/x.c");
    std::map<std::string, win::Access> got;
    for (const auto& g : grantsOf(s)) got[g.path] = g.access;
    EXPECT_EQ(got.at("C:/cache/jobs/1/out/build"), win::Access::write);
    EXPECT_EQ(got.at("C:/ws/p/a.c"), win::Access::read);
    EXPECT_EQ(got.at("C:/cache/jobs/1/drive"), win::Access::read);
    for (const auto& [path, access] : got) EXPECT_FALSE(path.starts_with("J:")) << path;

    s.mounts.push_back({"C:/ws/q", false, "J:/jolt/src"});
    EXPECT_TRUE(std::holds_alternative<std::string>(win::Grants(s)));
}

// A program with a drive letter gets quotes, which cmd.exe needs to start it
// in an AppContainer; what the command does stays the same (SANDBOX-001).
TEST(WindowsPlan, SANDBOX001_ACommandOfCmdNamesItsProgramsInQuotes) {
    auto file = [](const std::string& p) { return p == "C:\\Program Files\\x.exe"; };
    auto line = [&](const std::string& l) { return win::CmdLine(l, file); };
    EXPECT_EQ(line(R"(cmd.exe /C "cd . && C:\gcc\bin\gcc.exe a.o -o a.exe && cd .")"), R"(cmd.exe /S /C "cd . && "C:\gcc\bin\gcc.exe" a.o -o a.exe && cd .")");
    EXPECT_EQ(line(R"(cmd /c C:/gcc/bin/ar.exe qc a.a "b c.o" 2>&1)"), R"(cmd /S /c ""C:\gcc\bin\ar.exe" qc a.a "b c.o" 2>&1")");
    EXPECT_EQ(line(R"("C:\Windows\cmd.exe" /D /S /C "C:\a.exe|C:\b.exe & call C:\c.bat C:\d")"),
              R"("C:\Windows\cmd.exe" /D /S /C ""C:\a.exe"|"C:\b.exe" & call "C:\c.bat" C:\d")");
    // Quotes that are there, and those that cmd.exe takes away.
    EXPECT_EQ(line(R"(cmd /C "C:\Program Files\x.exe" y)"), R"(cmd /S /C ""C:\Program Files\x.exe" y")");
    EXPECT_EQ(line(R"(cmd /C ""C:\Program Files\x.exe" "y"")"), R"(cmd /S /C ""C:\Program Files\x.exe" "y"")");
    EXPECT_EQ(line(R"(cmd /C "C:\a.exe y")"), R"(cmd /S /C ""C:\a.exe" y")");
    // Words that are no program, and lines without a command.
    EXPECT_EQ(line(R"(cmd /C "echo C:\a ^& C:\b "& C:\c")"), R"(cmd /S /C "echo C:\a ^& C:\b "& C:\c")");
    EXPECT_EQ(line("cmd /D"), "cmd /D");
    EXPECT_EQ(line("cmd"), "cmd");
    // A '/' of its own path would start its options.
    EXPECT_EQ(line("J:/jolt/launch/cmd.exe /C \"cd .\""), "J:\\jolt\\launch\\cmd.exe /S /C \"cd .\"");
    // Once more changes nothing.
    const std::string once = line(R"(cmd /C "cd . && C:\a.exe")");
    EXPECT_EQ(line(once), once);
    EXPECT_TRUE(win::IsCmd("C:/Windows/System32/CMD.EXE"));
    EXPECT_FALSE(win::IsCmd("cmdx"));
}
