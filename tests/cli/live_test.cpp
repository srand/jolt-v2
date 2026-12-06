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
