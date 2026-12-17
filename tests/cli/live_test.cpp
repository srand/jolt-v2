// Tests of jolt build's terminal renderer (ENGINE-006 rules 14, 15 and 26):
// each change is one write, wrapped in synchronized output, that erases
// the live region by moving up its height, and lines are cut to the
// terminal's width less one column.
#include "cli/live.hpp"

#include <gopp/io.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

using jolt::cli::Live;

namespace {

// Records each write.
struct Writes : gopp::io::Writer {
    std::vector<std::string> calls;
    std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
        calls.emplace_back(reinterpret_cast<const char*>(p.data()), p.size());
        return {static_cast<gopp::isize>(p.size()), nullptr};
    }
    std::string all() const {
        std::string s;
        for (const auto& c : calls) s += c;
        return s;
    }
};

const std::string begin = "\x1b[?2026h", end = "\x1b[?2026l";

}  // namespace

TEST(Live, ENGINE006_ARegionUpdateIsOneSynchronizedWriteThatHidesTheCursor) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"↓ a http a.tar.gz 1.00 MB 1 MB/s", "1 succeeded, 0 cached, 1 running, 0 waiting, 0 failed"});
    ASSERT_EQ(w.calls.size(), 1u);
    EXPECT_EQ(w.calls[0], begin + "\x1b[?25l" + "↓ a http a.tar.gz 1.00 MB 1 MB/s\x1b[K\n1 succeeded, 0 cached, 1 running, 0 waiting, 0 failed\x1b[J" + end);
}

TEST(Live, ENGINE006_APrintErasesTheRegionByItsHeightAndDrawsItAgainInTheSameWrite) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"transfer", "status"});
    live.Print("succeeded a cxx.compile a.o (1.0 s)\n");
    ASSERT_EQ(w.calls.size(), 2u);
    // Up one row from the status line to the transfer line, cleared to the
    // end of the screen, the line, then the region again.
    EXPECT_EQ(w.calls[1], begin + "\r\x1b[1A\x1b[J" + "succeeded a cxx.compile a.o (1.0 s)\n" + "transfer\x1b[K\nstatus\x1b[J" + end);
}

TEST(Live, ENGINE006_ARegionThatDoesntChangeIsntWrittenAgain) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"status"});
    live.Update({"status"});
    EXPECT_EQ(w.calls.size(), 1u);
    live.Update({"status 2"});
    ASSERT_EQ(w.calls.size(), 2u);
    // One row: back to its start, overwritten, the rest cleared.
    EXPECT_EQ(w.calls[1], begin + "\rstatus 2\x1b[J" + end);
}

TEST(Live, ENGINE006_AShorterRegionClearsTheRowsItLeaves) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"t1", "t2", "status"});
    live.Update({"status"});
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_EQ(w.calls[1], begin + "\r\x1b[2Astatus\x1b[J" + end);
}

TEST(Live, ENGINE006_TextWithoutANewlineGetsOneSoThatTheRegionKeepsItsRows) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"status"});
    live.Print("warning: no newline");
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_EQ(w.calls[1], begin + "\r\x1b[J" + "warning: no newline\n" + "status\x1b[J" + end);
}

TEST(Live, ENGINE006_CloseErasesTheRegionAndShowsTheCursor) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"transfer", "status"});
    live.Close();
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_EQ(w.calls[1], begin + "\r\x1b[1A\x1b[J\x1b[?25h" + end);
    // Afterwards, lines go as they are, and the region is gone for good.
    live.Update({"status"});
    live.Print("build succeeded in 1.0 s\n");
    ASSERT_EQ(w.calls.size(), 3u);
    EXPECT_EQ(w.calls[2], "build succeeded in 1.0 s\n");
    live.Close();
    EXPECT_EQ(w.calls.size(), 3u);
}

TEST(Live, ENGINE006_TheCursorIsShownAgainWhenTheRendererGoes) {
    Writes w;
    {
        Live live(w, true, [] { return std::size_t(80); });
        live.Update({"status"});
    }
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_NE(w.calls[1].find("\x1b[?25h"), std::string::npos);
}

TEST(Live, ENGINE006_LinesAreCutToOneColumnLessThanTheWidthByDisplayWidth) {
    Writes w;
    std::size_t width = 10;
    Live live(w, true, [&] { return width; });
    // é is 2 bytes and 1 column, 漢 and 字 3 bytes and 2 columns each.
    live.Update({"aééé漢字bcdef"});
    ASSERT_EQ(w.calls.size(), 1u);
    // 9 columns: a, 3 é, 漢 and 字 (8), and b; never part of a character.
    EXPECT_NE(w.calls[0].find("aééé漢字b\x1b[J"), std::string::npos) << w.calls[0];
    // The terminal narrower: cut again, before the next frame.
    width = 6;
    live.Update({"aééé漢字bcdef"});
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_NE(w.calls[1].find("\raééé\x1b[J"), std::string::npos) << w.calls[1];
}

TEST(Live, ENGINE006_AWideCharacterThatDoesntFitIsLeftOut) {
    Writes w;
    Live live(w, true, [] { return std::size_t(5); });
    live.Update({"abc漢"});
    ASSERT_EQ(w.calls.size(), 1u);
    EXPECT_NE(w.calls[0].find("abc\x1b[J"), std::string::npos) << w.calls[0];
}

TEST(Live, ENGINE006_S06_WithoutATerminalTextGoesAsItIsAndNothingElse) {
    Writes w;
    Live live(w, false, [] { return std::size_t(80); });
    live.Update({"↓ a http a.tar.gz 1.00 MB 1 MB/s", "status"});
    live.Print("succeeded a http a.tar.gz (1.0 s)\n");
    live.Print("no newline");
    live.Close();
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_EQ(w.all(), "succeeded a http a.tar.gz (1.0 s)\nno newline");
}

TEST(Live, ENGINE006_EachPrintIsOneWriteWhateverTheOutputsSize) {
    Writes w;
    Live live(w, true, [] { return std::size_t(80); });
    live.Update({"status"});
    std::string big;
    for (int k = 0; k < 10000; ++k) big += "warning: line " + std::to_string(k) + "\n";
    live.Print("failed a cxx.compile a.o (1.0 s)\n" + big);
    ASSERT_EQ(w.calls.size(), 2u);
    EXPECT_TRUE(w.calls[1].starts_with(begin + "\r\x1b[J" + "failed a cxx.compile a.o (1.0 s)\n"));
    EXPECT_TRUE(w.calls[1].ends_with("status\x1b[J" + end));
}

// ---- a job's stderr on the client's stderr (ENGINE-006 rule 28)

namespace {

using jolt::sandbox::OutputPart;

// Two writers that record their writes in one sequence, as out and err.
struct Streams {
    struct Side : gopp::io::Writer {
        Streams* s;
        bool err;
        Side(Streams* s, bool err) : s(s), err(err) {}
        std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
            s->calls.emplace_back(err, std::string(reinterpret_cast<const char*>(p.data()), p.size()));
            return {static_cast<gopp::isize>(p.size()), nullptr};
        }
    };
    std::vector<std::pair<bool, std::string>> calls;  // (on err, bytes)
    Side out{this, false}, err{this, true};
    std::string of(bool onErr) const {
        std::string t;
        for (const auto& [e, b] : calls) {
            if (e == onErr) t += b;
        }
        return t;
    }
};

}  // namespace

TEST(Live, ENGINE006_S34_RedWrapsEachLineAndALastLineWithoutANewline) {
    EXPECT_EQ(jolt::cli::Red(""), "");
    EXPECT_EQ(jolt::cli::Red("a.c:3:1: error\n"), "\x1b[31ma.c:3:1: error\x1b[0m\n");
    EXPECT_EQ(jolt::cli::Red("one\n\ntwo"), "\x1b[31mone\x1b[0m\n\x1b[31m\x1b[0m\n\x1b[31mtwo\x1b[0m");
    // Escape codes the command wrote are kept.
    EXPECT_EQ(jolt::cli::Red("\x1b[1mbold\x1b[0m\n"), "\x1b[31m\x1b[1mbold\x1b[0m\x1b[0m\n");
}

TEST(Live, ENGINE006_S35_WithoutATerminalAJobsStderrGoesToErrAsItIs) {
    Streams s;
    Live live(s.out, false, [] { return std::size_t(80); }, s.err, false);
    live.PrintJob("failed a cxx.compile a.o (1.0 s)\n", {OutputPart{"a.c:3:1: error: expected ';'\n", true}});
    EXPECT_EQ(s.of(false), "failed a cxx.compile a.o (1.0 s)\n");
    EXPECT_EQ(s.of(true), "a.c:3:1: error: expected ';'\n");
    ASSERT_EQ(s.calls.size(), 2u);
    EXPECT_FALSE(s.calls[0].first);  // the line first
}

TEST(Live, ENGINE006_S34_OnATerminalAJobsStderrIsRedBetweenTheErasedAndTheRedrawnRegion) {
    Streams s;
    Live live(s.out, true, [] { return std::size_t(80); }, s.err, true);
    live.Update({"transfer", "status"});
    live.PrintJob("failed a cxx.compile a.o (1.0 s)\n",
                  {OutputPart{"In file included\n", false}, OutputPart{"a.c:3:1: error: expected ';'\n", true}, OutputPart{"done", false}});
    // The region drawn, then: erased and the line and stdout on out, the
    // red stderr on err, and the rest of stdout, with the newline it lacks,
    // and the region again on out.
    ASSERT_EQ(s.calls.size(), 4u);
    EXPECT_EQ(s.calls[1], std::pair(false, begin + "\r\x1b[1A\x1b[J" + "failed a cxx.compile a.o (1.0 s)\nIn file included\n"));
    EXPECT_EQ(s.calls[2], std::pair(true, std::string("\x1b[31ma.c:3:1: error: expected ';'\x1b[0m\n")));
    EXPECT_EQ(s.calls[3], std::pair(false, "done\n" + begin + "transfer\x1b[K\nstatus\x1b[J" + end));
}

TEST(Live, ENGINE006_S36_NotRedWhenNotAsked) {
    Streams s;
    Live live(s.out, true, [] { return std::size_t(80); }, s.err, false);
    live.PrintJob("failed a job x (1.0 s)\n", {OutputPart{"warning", true}});
    EXPECT_EQ(s.of(true), "warning\n");
    EXPECT_EQ(s.of(false), begin + "failed a job x (1.0 s)\n" + end);
}

TEST(Live, ENGINE006_S51_OnATerminalAJobsStdoutIsGreyAndItsLineIsnt) {
    EXPECT_EQ(jolt::cli::Grey("one\ntwo"), "\x1b[90mone\x1b[0m\n\x1b[90mtwo\x1b[0m");
    Streams s;
    Live live(s.out, false, [] { return std::size_t(80); }, s.err, true, true);
    live.PrintJob("succeeded app job out (1.0 s)\n",
                  {OutputPart{"-- Configuring done\n", false}, OutputPart{"warning\n", true}, OutputPart{"done", false}});
    EXPECT_EQ(s.of(false), "succeeded app job out (1.0 s)\n\x1b[90m-- Configuring done\x1b[0m\n\x1b[90mdone\x1b[0m\n");
    EXPECT_EQ(s.of(true), "\x1b[31mwarning\x1b[0m\n");
}

TEST(Live, ENGINE006_S51_NotGreyWhenNotAsked) {
    Streams s;
    Live live(s.out, false, [] { return std::size_t(80); }, s.err, false, false);
    live.PrintJob("succeeded app job out (1.0 s)\n", {OutputPart{"-- Configuring done\n", false}});
    EXPECT_EQ(s.of(false), "succeeded app job out (1.0 s)\n-- Configuring done\n");
}
