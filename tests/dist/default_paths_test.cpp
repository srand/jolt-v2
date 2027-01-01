// The default cluster directory and worker.conf (DIST-008 rules 1 and 15,
// DIST-002 rule 1).
#include "dist/default_paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <format>
#include <set>
#include <string>

namespace os = gopp::os;
namespace filepath = gopp::filepath;
using namespace jolt::dist;

namespace {

#if !defined(_WIN32)
// The regular user ada, who can write the directories of writable and has
// the files of files.
Account ada(std::set<std::string> writable = {}, std::set<std::string> files = {}) {
    Account a;
    a.state_home = "/home/ada/.local/state";
    a.config_home = "/home/ada/.config";
    a.can_write = [writable](const std::string& p) { return writable.contains(p); };
    a.exists = [files](const std::string& p) { return files.contains(p); };
    return a;
}

constexpr const char* OwnWorker = "/home/ada/.config/jolt/worker/worker.conf";
constexpr const char* SystemWorker = "/etc/jolt/worker.conf";
#endif

}  // namespace

#if defined(_WIN32)
TEST(DefaultPaths, DIST002_TheWorkersFileIsInProgramData) {
    auto [saved, was] = os::LookupEnv("ProgramData");
    os::Setenv("ProgramData", "D:\\Data");
    const std::string moved = DefaultWorkerConfig(), joined = DefaultJoinedWorkerConfig();
    os::Unsetenv("ProgramData");
    const std::string unset = DefaultWorkerConfig();
    if (was) os::Setenv("ProgramData", saved);
    EXPECT_EQ(moved, "D:/Data/jolt/worker.conf");
    EXPECT_EQ(joined, "D:/Data/jolt/worker.conf");
    EXPECT_EQ(unset, "C:/ProgramData/jolt/worker.conf");
}
#else
TEST(DefaultPaths, DIST008_S26_ARegularUsersClusterIsInTheirStateDirectory) {
    EXPECT_EQ(DefaultClusterDir(ada()), "/home/ada/.local/state/jolt/cluster");
}

TEST(DefaultPaths, DIST008_S27_RootAndAServiceAccountUseTheSystemsDirectory) {
    Account root = ada();
    root.root = true;
    EXPECT_EQ(DefaultClusterDir(root), "/var/lib/jolt/cluster");
    EXPECT_EQ(DefaultClusterDir(ada({"/var/lib/jolt/cluster"})), "/var/lib/jolt/cluster");
}

TEST(DefaultPaths, DIST008_AUserWithoutAHomeDirectoryUsesTheSystemsPaths) {
    Account a = ada();
    a.state_home = a.config_home = "";
    EXPECT_EQ(DefaultClusterDir(a), "/var/lib/jolt/cluster");
    EXPECT_EQ(DefaultWorkerConfig(a), SystemWorker);
    EXPECT_EQ(DefaultJoinedWorkerConfig(a), SystemWorker);
}

TEST(DefaultPaths, DIST002_S18_AUsersOwnWorkerConfIsReadInsteadOfTheSystems) {
    EXPECT_EQ(DefaultWorkerConfig(ada({}, {OwnWorker, SystemWorker})), OwnWorker);
    EXPECT_EQ(DefaultWorkerConfig(ada({}, {SystemWorker})), SystemWorker);
    // Neither exists: the one join would write.
    EXPECT_EQ(DefaultWorkerConfig(ada()), OwnWorker);
    EXPECT_EQ(DefaultWorkerConfig(ada({"/etc/jolt"})), SystemWorker);
    // Root has the system's only.
    Account root = ada({}, {OwnWorker});
    root.root = true;
    EXPECT_EQ(DefaultWorkerConfig(root), SystemWorker);
}

TEST(DefaultPaths, DIST008_S28_JoinWritesTheWorkerConfThatTheWorkerThenReads) {
    EXPECT_EQ(DefaultJoinedWorkerConfig(ada()), OwnWorker);
    EXPECT_EQ(DefaultJoinedWorkerConfig(ada({}, {SystemWorker})), OwnWorker);
    EXPECT_EQ(DefaultJoinedWorkerConfig(ada({"/etc/jolt"})), SystemWorker);
    // The user's own would be read before the system's, so join writes it.
    EXPECT_EQ(DefaultJoinedWorkerConfig(ada({"/etc/jolt"}, {OwnWorker})), OwnWorker);
    Account root = ada();
    root.root = true;
    EXPECT_EQ(DefaultJoinedWorkerConfig(root), SystemWorker);
}

TEST(DefaultPaths, DIST008_ADirectoryCanBeWrittenIfItsNearestExistingParentCan) {
    std::string base = filepath::Join(os::TempDir(), std::format("jolt-paths-{}", os::Getpid())).str();
    std::string closed = base + "/closed", file = base + "/file";
    ASSERT_FALSE(os::MkdirAll(closed, 0755));
    ASSERT_FALSE(os::WriteFile(file, "x", 0644));
    EXPECT_TRUE(CanWriteDir(base));
    EXPECT_TRUE(CanWriteDir(base + "/a/b"));
    EXPECT_FALSE(CanWriteDir(file));
    ASSERT_FALSE(os::Chmod(closed, 0500));
    if (os::Geteuid() != 0) {
        EXPECT_FALSE(CanWriteDir(closed));
        EXPECT_FALSE(CanWriteDir(closed + "/a/b"));
    }
    (void)os::Chmod(closed, 0700);
    (void)os::RemoveAll(base);
}
#endif
