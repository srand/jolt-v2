// Unit tests of jolt monitor's inputs, changes and lines (ENGINE-017 rules
// 2 to 4 and 6).
#include "cli/monitor.hpp"
#include "files/inputs.hpp"

#include <gtest/gtest.h>

using namespace jolt::cli;

namespace {

const std::string root = "/home/u/ws";

TEST(ENGINE017, Rule2_OnlyTheWorkspacesInputsAreWatched) {
    std::set<std::string> files = {
        "/home/u/ws/app/src/main.cpp",
        "/home/u/ws/jolt.workspace",
        "/home/u/ws/third_party/inc/jolt.build",  // an included workspace's recipe (DSL-022)
        "/home/u/ws/.jolt/out/linux-amd64-gcc/lib/liblib.a",
        "/home/u/ws/third_party/inc/.jolt/x",
        "/home/u/wsother/a.cpp",
        "/nix/store/abc-gcc/bin/g++",  // a toolchain's program (S12)
        "/usr/include/stdio.h",
        "/home/u/ws",
    };
    std::set<std::string> dirs = {"/home/u/ws/app/src", "/home/u/ws", "/home/u/ws/.jolt", "/usr/include"};
    WatchSet w = WorkspaceInputs(root, files, dirs);
    EXPECT_EQ(w.files, (std::set<std::string>{"app/src/main.cpp", "jolt.workspace", "third_party/inc/jolt.build"}));
    EXPECT_EQ(w.dirs, (std::set<std::string>{".", "app/src"}));
    EXPECT_EQ(w.Count(), 5u);
}

TEST(ENGINE017, Rule2_NothingInAnExcludedDirectoryIsWatched) {
    // The workspace's exclude list and an included workspace's own,
    // relative to the workspace root as the session records them.
    std::set<std::string> excluded = {"/home/u/ws/vendor", "/home/u/ws/third_party/inc/tests", "/home/u/other"};
    std::set<std::string> files = {
        "/home/u/ws/app/main.cpp",
        "/home/u/ws/vendor/x.cpp",
        "/home/u/ws/vendor/sub/y.cpp",
        "/home/u/ws/vendors/z.cpp",
        "/home/u/ws/third_party/inc/tests/t.cpp",
        "/home/u/ws/third_party/inc/src/s.cpp",
    };
    std::set<std::string> dirs = {"/home/u/ws/vendor", "/home/u/ws/vendor/sub", "/home/u/ws/app", "/home/u/ws/rules"};
    WatchSet w = WorkspaceInputs(root, files, dirs, excluded);
    EXPECT_EQ(w.files, (std::set<std::string>{"app/main.cpp", "vendors/z.cpp", "third_party/inc/src/s.cpp"}));
    EXPECT_EQ(w.dirs, (std::set<std::string>{"app", "rules"}));
    EXPECT_EQ(w.excluded, (std::set<std::string>{"vendor", "third_party/inc/tests"}));
    EXPECT_EQ(w.Count(), 5u);
    EXPECT_TRUE(IsExcluded(w.excluded, "vendor"));
    EXPECT_TRUE(IsExcluded(w.excluded, "vendor/a/b"));
    EXPECT_FALSE(IsExcluded(w.excluded, "vendors"));
    EXPECT_FALSE(IsExcluded(w.excluded, "."));
    // Nothing that happens in one is a change, even in a watched directory.
    w.dirs.insert(".");
    PathEvent created;
    created.created = true;
    auto same = [] { return true; };
    EXPECT_FALSE(IsChange(w, "vendor", created, same));
    EXPECT_FALSE(IsChange(w, "vendor/new.cpp", created, same));
    EXPECT_TRUE(IsChange(w, "new.cpp", created, same));
    EXPECT_TRUE(IsChange(w, "rules/new.rules", created, same));
}

TEST(ENGINE017, Rule2_WorkspacePath) {
    EXPECT_EQ(WorkspacePath(root, "/home/u/ws"), ".");
    EXPECT_EQ(WorkspacePath(root, "/home/u/ws/a/../b.cpp"), "b.cpp");
    EXPECT_EQ(WorkspacePath(root, "/home/u/ws/.jolt"), std::nullopt);
    EXPECT_EQ(WorkspacePath(root, "/home/u/ws/a/.jolt/b"), std::nullopt);
    EXPECT_EQ(WorkspacePath(root, "/home/u/ws/a/.jolty/b"), "a/.jolty/b");
    EXPECT_EQ(WorkspacePath(root, "/home/u/w"), std::nullopt);
    EXPECT_EQ(WorkspacePath(root, "/home/u/wsx/a"), std::nullopt);
}

TEST(ENGINE017, Rule2_TheInputLogRecordsOnlyWhileSet) {
    jolt::files::InputLog log;
    jolt::files::RecordFile("/before");
    jolt::files::SetInputLog(&log);
    jolt::files::RecordFile("/a/./b");
    jolt::files::RecordDir("/a/c/");
    jolt::files::SetInputLog(nullptr);
    jolt::files::RecordFile("/after");
    EXPECT_EQ(log.Files(), (std::set<std::string>{"/a/b"}));
    EXPECT_EQ(log.Dirs(), (std::set<std::string>{"/a/c"}));
}

TEST(ENGINE017, Rule3_WhatIsAChange) {
    WatchSet w;
    w.files = {"app/src/main.cpp", "jolt.workspace"};
    w.dirs = {"app/src"};
    auto same = [] { return true; };
    auto differs = [] { return false; };
    PathEvent write{.written = true}, create{.created = true}, remove{.removed = true}, attrib{.attrib = true};
    // A watched file: written, deleted, renamed or replaced.
    EXPECT_TRUE(IsChange(w, "app/src/main.cpp", write, same));
    EXPECT_TRUE(IsChange(w, "app/src/main.cpp", remove, same));
    EXPECT_TRUE(IsChange(w, "jolt.workspace", create, same));
    // Its attributes alone: a change only if its size or modification time is.
    EXPECT_FALSE(IsChange(w, "app/src/main.cpp", attrib, same));
    EXPECT_TRUE(IsChange(w, "app/src/main.cpp", attrib, differs));
    // An entry created, deleted or renamed in a watched directory, not one written.
    EXPECT_TRUE(IsChange(w, "app/src/util.cpp", create, same));
    EXPECT_TRUE(IsChange(w, "app/src/old.cpp", remove, same));
    EXPECT_FALSE(IsChange(w, "app/src/notes.txt", write, same));
    EXPECT_TRUE(IsChange(w, "app/src", remove, same));
    // A file beside a watched file, in a directory that isn't watched (S08).
    EXPECT_FALSE(IsChange(w, "README.md", create, same));
    EXPECT_FALSE(IsChange(w, "README.md", write, same));
    EXPECT_FALSE(IsChange(w, "app/src/sub/x.cpp", create, same));
}

TEST(ENGINE017, Rule4_TheChangedLineNamesAtMostFiveFiles) {
    EXPECT_EQ(ChangedLine({"app/src/main.cpp"}), "changed: app/src/main.cpp");
    EXPECT_EQ(ChangedLine({"app/src/main.cpp", "app/lib.cpp"}), "changed: app/lib.cpp and app/src/main.cpp");
    EXPECT_EQ(ChangedLine({"a", "b", "c"}), "changed: a, b and c");
    EXPECT_EQ(ChangedLine({"a", "b", "c", "d", "e"}), "changed: a, b, c, d and e");
    EXPECT_EQ(ChangedLine({"a", "b", "c", "d", "e", "f", "g"}), "changed: a, b, c, d, e and 2 more");
}

TEST(ENGINE017, Rule6_TheWatchingLine) {
    EXPECT_EQ(WatchingLine(7), "watching 7 files; Ctrl-C to stop");
}

}  // namespace
