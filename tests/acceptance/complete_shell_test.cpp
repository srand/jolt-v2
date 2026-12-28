// Shell completion of build requests in a real bash (CLI-001): the script
// jolt completion bash prints, loaded with bash-completion, completing a
// command line as readline would, with jolt the test program through a link
// (tests/sandbox/helper.hpp). Skipped where the machine has no bash or no
// bash-completion, as in jolt.verify's sandbox.
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>

#include <gtest/gtest.h>

#include <span>
#include <string>
#include <vector>

using namespace jolt::testing;

namespace {

// Calls bash-completion's entry point as readline does for the words of
// the line, with COMP_WORDBREAKS as given, and prints COMPREPLY, a line
// each, then whether the script turned off the space after a candidate.
const char* driver = R"(source "$BASH_COMPLETION_FILE"
source "$JOLT_SCRIPT"
type() { if [[ $1 == -t && $2 == compopt ]]; then echo builtin; else builtin type "$@"; fi; }
compopt() { [[ $1 == -o && $2 == nospace ]] && nospace=1; [[ $1 == +o && $2 == default ]] && nofile=1; return 0; }
nospace=0
nofile=0
COMP_WORDBREAKS=$WORDBREAKS
COMP_LINE=$LINE
COMP_POINT=${#LINE}
COMP_WORDS=("$@")
COMP_CWORD=$(($# - 1))
COMP_TYPE=9
__start_jolt
printf 'reply:%s\n' "${COMPREPLY[@]}"
echo "nospace=$nospace"
echo "nofile=$nofile"
)";

class CompleteShellTest : public ::testing::Test {
protected:
    std::string base, ws, bin, bash, bashCompletion;

    void SetUp() override {
        auto b = OnPath("bash");
        bashCompletion = "/usr/share/bash-completion/bash_completion";
        if (!b || !Exists(bashCompletion)) GTEST_SKIP() << "no bash with bash-completion on this machine";
        bash = *b;
        base = Join(TempDir(), "jolt-complete-shell-" + std::to_string(gopp::os::Getpid()) + "-" +
                                   ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        bin = Join(base, "bin");
        MkdirAll(bin);
        ASSERT_TRUE(Symlink(HelperProgram(), Join(bin, "jolt")));
        WriteFile(Join(ws, "jolt.workspace"), R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        WriteFile(Join(ws, "rules/r.rules"), R"(host sh

rule levels {
  use host.sh
  job {
    outputs = ["src/a.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["src/cli/main.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["liblib.a"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
}
)");
        WriteFile(Join(ws, "lib/jolt.build"),
                  "task lib {\n  param debug: bool = false\n  param opt: int in [0, 1, 2, 3] = 0\n  use rule.levels\n}\n");
        WriteFile(Join(ws, "net/jolt.build"), "task libnet {\n}\n");
        WriteFile(Join(ws, "app/jolt.build"), "task app {\n  param name: string = \"x\"\n}\n");
        WriteFile(Join(ws, "notes.txt"), "");
        WriteFile(Join(base, "driver.sh"), driver);
        auto script = gopp::os::exec::Command(Join(bin, "jolt"), "completion", "bash");
        script->Dir = ws;
        auto [text, err] = script->Output();
        ASSERT_FALSE(err) << err.Error().str();
        WriteFile(Join(base, "jolt.bash"), gopp::asStringView(text));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    // bash's words of line: split at white space and at each character of
    // wordbreaks, which is a word of its own.
    static std::vector<std::string> words(const std::string& line, const std::string& wordbreaks) {
        std::vector<std::string> out;
        std::string w;
        bool pending = false;
        for (char c : line) {
            if (c == ' ') {
                if (pending) out.push_back(w);
                w.clear();
                pending = false;
                continue;
            }
            if (wordbreaks.find(c) != std::string::npos) {
                if (pending) out.push_back(w);
                out.push_back(std::string(1, c));
                w.clear();
                pending = false;
                continue;
            }
            w += c;
            pending = true;
        }
        if (pending || line.ends_with(' ') || (!line.empty() && wordbreaks.find(line.back()) != std::string::npos)) out.push_back(w);
        return out;
    }

    struct Result {
        std::vector<std::string> reply;
        bool nospace = false;
        bool nofile = false;  // no file names when there are no candidates
        std::string line;  // the line after Tab with a single candidate, as readline makes it
        std::string out;
    };

    Result tab(const std::string& line, const std::string& wordbreaks) {
        std::string breaks;
        for (char c : wordbreaks) {
            if (c != ' ') breaks += c;
        }
        auto w = words(line, breaks);
        std::vector<gopp::string> args{gopp::string("--norc"), gopp::string("--noprofile"), gopp::string(Join(base, "driver.sh"))};
        for (const auto& x : w) args.push_back(gopp::string(x));
        auto cmd = gopp::os::exec::Command(bash, std::span<const gopp::string>(args));
        cmd->Dir = ws;
        cmd->Env = gopp::os::Environ();
        for (std::string v : {"PATH=" + bin + jolt::testing::PathSep + std::string(gopp::os::Getenv("PATH").view()), "BASH_COMPLETION_FILE=" + bashCompletion,
                              "JOLT_SCRIPT=" + Join(base, "jolt.bash"), "WORDBREAKS=" + wordbreaks, "LINE=" + line,
                              "XDG_CACHE_HOME=" + Join(base, "xdg-cache")}) {
            cmd->Env = gopp::append(cmd->Env, gopp::string(v));
        }
        auto [out, err] = cmd->Output();
        Result r;
        r.out = std::string(gopp::asStringView(out));
        for (std::size_t at = 0; at < r.out.size();) {
            std::size_t nl = r.out.find('\n', at);
            if (nl == std::string::npos) nl = r.out.size();
            std::string l = r.out.substr(at, nl - at);
            at = nl + 1;
            if (l.starts_with("reply:") && l.size() > 6) r.reply.push_back(l.substr(6));
            if (l == "nospace=1") r.nospace = true;
            if (l == "nofile=1") r.nofile = true;
        }
        // Readline replaces its word, which starts after the line's last
        // word break, with the single candidate, and a space unless the
        // script turned it off.
        if (r.reply.size() == 1) {
            std::size_t start = line.find_last_of(wordbreaks);
            start = start == std::string::npos ? 0 : start + 1;
            // As the shell passes it on: without the backslashes printf
            // %q put in.
            std::string reply;
            for (std::size_t k = 0; k < r.reply[0].size(); ++k) {
                if (r.reply[0][k] == '\\' && k + 1 < r.reply[0].size()) ++k;
                reply += r.reply[0][k];
            }
            r.line = line.substr(0, start) + reply + (r.nospace ? "" : " ");
        }
        return r;
    }
};

// bash's default word breaks, with '@' (non-interactive bash) and without
// it (an interactive one).
const std::string withAt = " \t\n\"'@><=;|&(:";
const std::string withoutAt = " \t\n\"'><=;|&(:";

}  // namespace

TEST_F(CompleteShellTest, CLI001_S01_BashCompletesTaskNames) {
    auto r = tab("jolt build li", withAt);
    EXPECT_EQ(r.reply, (std::vector<std::string>{"lib", "libnet"})) << r.out;
}

TEST_F(CompleteShellTest, CLI001_S04_ATaskNameIsCompletedWithoutASpace) {
    auto r = tab("jolt build ap", withAt);
    EXPECT_EQ(r.line, "jolt build app") << r.out;
}

TEST_F(CompleteShellTest, CLI001_S09_NoFileNamesWhenNothingIsOffered) {
    // A parameter without allowed values: no candidate, and bash's file
    // completion, which would offer notes.txt, is turned off.
    auto r = tab("jolt build app:name=", withAt);
    EXPECT_TRUE(r.reply.empty()) << r.out;
    EXPECT_TRUE(r.nofile) << r.out;
    r = tab("jolt build nosuch:", withAt);
    EXPECT_TRUE(r.reply.empty()) << r.out;
    EXPECT_TRUE(r.nofile) << r.out;
}

TEST_F(CompleteShellTest, CLI001_S14_AWholeOutputIsCompletedWithASpace) {
    for (const auto& wb : {withAt, withoutAt}) {
        auto r = tab("jolt build lib@linux-amd64-gcc:liblib", wb);
        EXPECT_EQ(r.line, "jolt build lib@linux-amd64-gcc:liblib.a ") << r.out;
    }
}

TEST_F(CompleteShellTest, CLI001_S22_ADirectoryOfOutputsIsCompletedWithoutASpace) {
    auto r = tab("jolt build lib@linux-amd64-gcc:src/c", withAt);
    EXPECT_EQ(r.line, "jolt build lib@linux-amd64-gcc:src/cli/") << r.out;
}

TEST_F(CompleteShellTest, CLI001_EachCandidateReplacesTheWholeWordWhateverBashBreaksWordsAt) {
    // Rule 12: lib:de gives lib:debug=, never lib:lib:debug=, whether bash
    // breaks words at ':', '=' and '@' or not.
    for (const auto& wb : {withAt, withoutAt, std::string(" \t\n")}) {
        auto r = tab("jolt build lib:de", wb);
        EXPECT_EQ(r.line, "jolt build lib:debug=") << r.out;
        r = tab("jolt build lib:debug=t", wb);
        EXPECT_EQ(r.line, "jolt build lib:debug=true") << r.out;
        r = tab("jolt build lib:debug=true,o", wb);
        EXPECT_EQ(r.line, "jolt build lib:debug=true,opt=") << r.out;
        r = tab("jolt build lib:debug=true@li", wb);
        EXPECT_EQ(r.line, "jolt build lib:debug=true@linux-amd64-gcc") << r.out;
        r = tab("jolt build -d lib:o", wb);
        EXPECT_EQ(r.line, "jolt build -d lib:opt=") << r.out;
    }
}
