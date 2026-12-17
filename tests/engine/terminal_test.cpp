// Tests of what a terminal shows of a build below its lines (ENGINE-006
// rules 14 and 26): display widths, transfer lines and the transfers of a
// build.
#include "engine/session.hpp"
#include "engine/terminal.hpp"

#include <gtest/gtest.h>

#include <chrono>

using namespace jolt::engine;

TEST(Terminal, ENGINE006_DisplayWidthCountsColumnsNotBytes) {
    EXPECT_EQ(DisplayWidth("abc"), 3u);
    EXPECT_EQ(DisplayWidth("ééé"), 3u);       // 2 bytes each
    EXPECT_EQ(DisplayWidth("漢字"), 4u);       // wide
    EXPECT_EQ(DisplayWidth("━━━╸───"), 7u);    // 3 bytes each
    EXPECT_EQ(DisplayWidth("é"), 1u);    // a combining mark takes none
    EXPECT_EQ(DisplayWidth("\x1b[31mred\x1b[0m"), 3u);
    EXPECT_EQ(DisplayWidth("\xff"), 1u);       // not UTF-8
}

TEST(Terminal, ENGINE006_CutToWidthNeverCutsInsideACharacterOrAnEscapeSequence) {
    EXPECT_EQ(CutToWidth("abcdef", 4), "abcd");
    EXPECT_EQ(CutToWidth("abc", 10), "abc");
    EXPECT_EQ(CutToWidth("ééé", 2), "éé");
    EXPECT_EQ(CutToWidth("a漢字", 2), "a");
    EXPECT_EQ(CutToWidth("a漢字", 3), "a漢");
    EXPECT_EQ(CutToWidth("\x1b[31mred\x1b[0m", 2), "\x1b[31mre");
    EXPECT_EQ(CutToWidth("\xe6\xbc", 5), "\xe6\xbc");  // a truncated sequence: bytes of 1 column each
    EXPECT_EQ(CutToWidth("abc", 0), "");
}

TEST(Terminal, ENGINE006_S05_TheStatusLineIsCutByDisplayWidth) {
    BuildStatus s;
    s.longest = "漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字漢字";
    s.longest_seconds = 1;
    std::string t = StatusText(s, 80);
    EXPECT_LE(DisplayWidth(t), 80u);
    EXPECT_GE(DisplayWidth(t), 79u);
}

TEST(Terminal, ENGINE006_SizesHaveThreeSignificantDigitsInPowersOf1000) {
    EXPECT_EQ(SizeText(141'000'000), "141 MB");
    EXPECT_EQ(SizeText(31'040'000), "31.0 MB");
    EXPECT_EQ(SizeText(1'500), "1.50 kB");
    EXPECT_EQ(SizeText(999'400), "999 kB");
    EXPECT_EQ(SizeText(999'600), "1.00 MB");  // rounded into the next unit
    EXPECT_EQ(SizeText(2'340'000'000), "2.34 GB");
    EXPECT_EQ(SizeText(512), "0.512 kB");
    EXPECT_EQ(SizeText(0), "0 kB");
}

TEST(Terminal, ENGINE006_S29_ATransferLineHasABarThePercentageTheBytesAndTheRate) {
    TransferStatus t;
    t.name = "boost.src http.get boost_1_86_0.tar.gz";
    t.done = 31'040'000;
    t.total = 141'000'000;
    t.rate = 12'000'000;
    EXPECT_EQ(TransferLine(t), "↓ boost.src http.get boost_1_86_0.tar.gz ━━━╸─────────── 22% 31.0/141 MB 12.0 MB/s");
    t.upload = true;
    t.done = 0;
    t.rate = 0;
    EXPECT_EQ(TransferLine(t), "↑ boost.src http.get boost_1_86_0.tar.gz ─────────────── 0% 0/141 MB 0 kB/s");
    t.done = 141'000'000;
    t.rate = 1'500'000;
    EXPECT_EQ(TransferLine(t), "↑ boost.src http.get boost_1_86_0.tar.gz ━━━━━━━━━━━━━━━ 100% 141/141 MB 1.50 MB/s");
    t.done = 0;
    t.total = 0;  // nothing to move: done
    EXPECT_EQ(TransferLine(t), "↑ boost.src http.get boost_1_86_0.tar.gz ━━━━━━━━━━━━━━━ 100% 0/0 kB 1.50 MB/s");
}

TEST(Terminal, ENGINE006_ATransferWithoutATotalHasTheBytesAndTheRateOnly) {
    TransferStatus t;
    t.name = "deps go.modules modcache/";
    t.done = 5'000'000;
    t.rate = 1'230'000;
    EXPECT_EQ(TransferLine(t), "↓ deps go.modules modcache/ 5.00 MB 1.23 MB/s");
}

TEST(Terminal, ENGINE006_S30_AtMost4TransferLinesThenHowManyMore) {
    std::vector<TransferStatus> ts(6);
    for (std::size_t k = 0; k < ts.size(); ++k) ts[k].name = "t" + std::to_string(k);
    auto lines = TransferLines(ts);
    ASSERT_EQ(lines.size(), 5u);
    for (std::size_t k = 0; k < 4; ++k) EXPECT_TRUE(lines[k].starts_with("↓ t" + std::to_string(k) + " ")) << lines[k];
    EXPECT_EQ(lines[4], "and 2 more transfers");
    ts.resize(4);
    EXPECT_EQ(TransferLines(ts).size(), 4u);
    EXPECT_TRUE(TransferLines({}).empty());
}

TEST(Terminal, ENGINE006_S33_OneMoreTransferIsNamedInTheSingular) {
    std::vector<TransferStatus> ts(5);
    for (std::size_t k = 0; k < ts.size(); ++k) ts[k].name = "t" + std::to_string(k);
    auto lines = TransferLines(ts);
    ASSERT_EQ(lines.size(), 5u);
    EXPECT_EQ(lines[4], "and 1 more transfer");
}

TEST(Terminal, ENGINE006_ATransferIsShownFromItsFirstByteInTheOrderTransfersStarted) {
    int ended = 0;
    Transfers board([&] { ++ended; });
    auto a = board.Start("a", false);
    auto b = board.Start("b", true);
    EXPECT_TRUE(board.Snapshot().empty());
    b->Add(10);
    a->SetTotal(100);
    auto s = board.Snapshot();
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].name, "a");
    EXPECT_EQ(s[0].total.value_or(-1), 100);
    EXPECT_EQ(s[1].name, "b");
    EXPECT_TRUE(s[1].upload);
    EXPECT_EQ(s[1].done, 10);
    EXPECT_FALSE(s[1].total);
    // An attempt that starts over gives its bytes back.
    b->Add(-10);
    EXPECT_EQ(board.Snapshot()[1].done, 0);
    board.End(a);
    EXPECT_EQ(ended, 1);
    ASSERT_EQ(board.Snapshot().size(), 1u);
    // One that never showed goes without a redraw.
    auto c = board.Start("c", false);
    board.End(c);
    EXPECT_EQ(ended, 1);
}

TEST(Terminal, ENGINE006_TheRateIsOverTheLast2Seconds) {
    Transfers board;
    auto t0 = Transfers::Clock::now();
    auto a = board.Start("a", false);
    using std::chrono::milliseconds;
    // 1 MB a second for 3 s, then 4 MB a second for 2 s.
    for (int k = 1; k <= 30; ++k) board.AddAt(a, 100'000, t0 + milliseconds(100 * k));
    for (int k = 31; k <= 50; ++k) board.AddAt(a, 400'000, t0 + milliseconds(100 * k));
    auto s = board.Snapshot(t0 + milliseconds(5000));
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].done, 3'000'000 + 8'000'000);
    EXPECT_NEAR(s[0].rate, 4'000'000, 1);
    // Nothing for a while: the rate falls.
    s = board.Snapshot(t0 + milliseconds(8000));
    EXPECT_NEAR(s[0].rate, 0, 1);
}

TEST(Terminal, ENGINE006_S41_LinesAreNamedByTheirJob) {
    OutputWindow w;
    w.Write("boost@linux-amd64-gcc cmake.configure build", "-- Looking for pthread.h\n");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"boost@linux-amd64-gcc cmake.configure build: -- Looking for pthread.h"});
}

TEST(Terminal, ENGINE006_S43_AnOpenLineShowsWhatFollowsItsLastCarriageReturnWithoutControlCharacters) {
    OutputWindow w;
    w.Write("app@linux-amd64-gcc job out", "\x1b[1m10%\x1b[0m\r\x1b[1m55%\x1b[0m");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"app@linux-amd64-gcc job out: 55%"});
}

TEST(Terminal, ENGINE006_S50_AProgressDisplayThatEndsEachUpdateWithACarriageReturnShowsItsLatestUpdate) {
    OutputWindow w;
    w.Write("app@linux-amd64-gcc job out", "10%\r");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"app@linux-amd64-gcc job out: 10%"});
    w.Write("app@linux-amd64-gcc job out", "55%\r");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"app@linux-amd64-gcc job out: 55%"});
    // In one write too, and with several carriage returns in a row.
    OutputWindow v;
    v.Write("j", "1%\r2%\r\r");
    EXPECT_EQ(v.Lines(), std::vector<std::string>{"j: 2%"});
    // What follows the carriage return replaces the text, not only its start.
    v.Write("j", "x");
    EXPECT_EQ(v.Lines(), std::vector<std::string>{"j: x"});
}

TEST(Terminal, ENGINE006_S44_TheWindowHoldsTheLast10LinesOfAllJobsInTheOrderTheyArrived) {
    OutputWindow w;
    for (int k = 1; k <= 8; ++k) {
        w.Write("a", "a" + std::to_string(k) + "\n");
        w.Write("b", "b" + std::to_string(k) + "\n");
    }
    auto lines = w.Lines();
    ASSERT_EQ(lines.size(), 10u);
    EXPECT_EQ(lines.front(), "a: a4");
    EXPECT_EQ(lines[1], "b: b4");
    EXPECT_EQ(lines.back(), "b: b8");
    EXPECT_EQ(w.Lines(3).size(), 3u);
}

TEST(Terminal, ENGINE006_TabsBecomeSpacesAndBlankLinesArentShown) {
    OutputWindow w;
    w.Write("j", "a\tb\n\n   \n\x1b[0m\n\t\nx\r\ny\r\n");
    EXPECT_EQ(w.Lines(), (std::vector<std::string>{"j: a b", "j: x", "j: y"}));
}

TEST(Terminal, ENGINE006_AnOpenLineKeepsOnlyWhatFollowsItsLastCarriageReturn) {
    OutputWindow w;
    for (int k = 0; k < 100000; ++k) w.Write("j", "\r" + std::to_string(k % 100) + "%");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"j: 99%"});
    // A CRLF split between two writes doesn't blank the line.
    OutputWindow v;
    v.Write("j", "done\r");
    v.Write("j", "\n");
    v.Write("j", "next");
    EXPECT_EQ(v.Lines(), (std::vector<std::string>{"j: done", "j: next"}));
}

TEST(Terminal, ENGINE006_AnEndedJobsLaterWritesAreIgnored) {
    OutputWindow w;
    w.Write("j", "open");
    w.Write("k", "other\n");
    w.End("j");
    w.Write("j", " more\nlate\n");
    EXPECT_EQ(w.Lines(), (std::vector<std::string>{"j: open", "k: other"}));
}

TEST(Terminal, ENGINE006_TheWindowIsAtMost10LinesOrHalfTheTerminal) {
    EXPECT_EQ(WindowHeight(40), 10u);
    EXPECT_EQ(WindowHeight(12), 6u);
    EXPECT_EQ(WindowHeight(1), 0u);
}

TEST(Terminal, ENGINE006_LinesWithoutAVisibleCharacterDontPushVisibleLinesOut) {
    OutputWindow w;
    for (int k = 1; k <= 10; ++k) w.Write("a", "line " + std::to_string(k) + "\n");
    for (int k = 0; k < 100; ++k) {
        w.Write("b", "   \n");
        w.Write("b", "\x1b[0m\n");
        w.Write("b", "x\r  \n");
    }
    auto lines = w.Lines();
    ASSERT_EQ(lines.size(), 10u);
    EXPECT_EQ(lines.front(), "a: line 1");
    EXPECT_EQ(lines.back(), "a: line 10");
}

TEST(Terminal, ENGINE006_Utf8SurvivesAndLinesZeroIsEmpty) {
    OutputWindow w;
    w.Write("j", "é→ü\n");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"j: é→ü"});
    EXPECT_TRUE(w.Lines(0).empty());
}

TEST(Terminal, ENGINE006_ACarriageReturnAfterTheCapStillResetsTheLine) {
    OutputWindow w;
    w.Write("j", std::string(70 * 1024, 'x'));
    w.Write("j", "\r42%");
    EXPECT_EQ(w.Lines(), std::vector<std::string>{"j: 42%"});
}

TEST(Terminal, ENGINE006_S46_ASilentJobIsDueEachInterval) {
    using Clock = SilentJobs::Clock;
    const auto t0 = Clock::now();
    const auto min = std::chrono::seconds(60);
    const std::string job = "boost@linux-amd64-gcc cmake.configure build";
    SilentJobs s;
    s.Started(job, t0);
    EXPECT_TRUE(s.Due(t0 + std::chrono::seconds(59), min).empty());
    EXPECT_EQ(s.Due(t0 + min, min), std::vector<std::string>{"running " + job + " (1 min 0 s)\n"});
    EXPECT_TRUE(s.Due(t0 + min + std::chrono::seconds(30), min).empty());
    EXPECT_EQ(s.Due(t0 + 2 * min, min), std::vector<std::string>{"running " + job + " (2 min 0 s)\n"});
}

TEST(Terminal, ENGINE006_RunningLinesDontDriftWithLateTicks) {
    using Clock = SilentJobs::Clock;
    const auto t0 = Clock::now();
    const auto min = std::chrono::seconds(60);
    SilentJobs s;
    s.Started("j", t0);
    EXPECT_EQ(s.Due(t0 + std::chrono::milliseconds(60200), min), std::vector<std::string>{"running j (1 min 0 s)\n"});
    EXPECT_EQ(s.Due(t0 + std::chrono::milliseconds(120100), min), std::vector<std::string>{"running j (2 min 0 s)\n"});
    // A tick that comes after several intervals gives one line.
    EXPECT_EQ(s.Due(t0 + std::chrono::seconds(300), min), std::vector<std::string>{"running j (5 min 0 s)\n"});
    EXPECT_TRUE(s.Due(t0 + std::chrono::seconds(310), min).empty());
}

TEST(Terminal, ENGINE006_S49_AJobThatWritesIsNeverDue) {
    using Clock = SilentJobs::Clock;
    const auto t0 = Clock::now();
    SilentJobs s;
    s.Started("a", t0);
    for (int k = 1; k <= 10; ++k) {
        s.Wrote("a", t0 + std::chrono::seconds(10 * k));
        EXPECT_TRUE(s.Due(t0 + std::chrono::seconds(10 * k + 1), std::chrono::seconds(60)).empty());
    }
}

TEST(Terminal, ENGINE006_AnEndedJobIsNeverDue) {
    using Clock = SilentJobs::Clock;
    const auto t0 = Clock::now();
    SilentJobs s;
    s.Started("a", t0);
    s.Started("b", t0 + std::chrono::seconds(1));
    s.Ended("a");
    s.Wrote("a", t0 + std::chrono::seconds(2));  // not running: ignored
    EXPECT_EQ(s.Due(t0 + std::chrono::seconds(100), std::chrono::seconds(60)), std::vector<std::string>{"running b (1 min 39 s)\n"});
}
