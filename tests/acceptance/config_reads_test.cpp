// Fingerprints count only the configuration attributes a task reads
// (DSL-006), also through switches (DSL-013).
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const char* rules = R"(rule plain {
  param defines: list<string> = []
  job {
    outputs = ["out"]
    run     = ["cc"] + defines
  }
}
rule board {
  job {
    outputs = ["fw"]
    run     = ["cc", "-DBOARD_${config.board}"]
  }
}
)";

class ConfigReadsTest : public ::testing::Test {
protected:
    fs::path ws, cache;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("config-reads-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        configure("amd64", "stm32f4");
        write("build/rules/standins.rules", rules);
        // lib reads os only; firmware reads board.
        write("lib/jolt.build", R"(task lib {
  use rule.plain
  switch config.os {
    case "linux" { plain.defines += ["LINUX"] }
  }
}
)");
        write("firmware/jolt.build", "task firmware {\n  use rule.plain\n  plain.defines = [\"BOARD_${config.board}\"]\n}\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    // The configuration "c" with this arch and board.
    void configure(const std::string& arch, const std::string& board) {
        write("jolt.workspace", R"(workspace {
  default_config = c
  rules          = "build/rules"
}
config c {
  os        = "linux"
  arch      = ")" + arch + R"("
  toolchain = "gcc"
  board     = ")" + board + R"("
}
)");
    }
    // The fingerprints of the request's jobs, in order.
    std::vector<std::string> fingerprints(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, request, InspectLevel::debug);
        std::vector<std::string> out;
        if (r.exit_code != 0 || !r.inspection) {
            std::string e;
            for (const auto& x : r.errors) e += x + "\n";
            ADD_FAILURE() << "inspecting " << request << " failed: " << e;
            return out;
        }
        for (const auto& j : r.inspection->jobs) {
            EXPECT_TRUE(j.fingerprint) << j.name;
            out.push_back(j.fingerprint.value_or(""));
        }
        EXPECT_FALSE(out.empty()) << request;
        return out;
    }
};

}  // namespace

TEST_F(ConfigReadsTest, DSL006_S01_AnUnreadAttributeDoesntChangeTheFingerprint) {
    auto before = fingerprints("lib");
    configure("amd64", "stm32h7");
    EXPECT_EQ(fingerprints("lib"), before);
}

TEST_F(ConfigReadsTest, DSL006_S02_AReadAttributeChangesTheFingerprint) {
    auto before = fingerprints("firmware");
    configure("amd64", "stm32h7");
    auto after = fingerprints("firmware");
    ASSERT_EQ(after.size(), before.size());
    EXPECT_NE(after, before);
}

TEST_F(ConfigReadsTest, DSL006_S03_OsArchitectureAndToolchainAlwaysCount) {
    auto before = fingerprints("lib");
    configure("arm64", "stm32f4");
    auto after = fingerprints("lib");
    ASSERT_EQ(after.size(), before.size());
    EXPECT_NE(after, before);
}

TEST_F(ConfigReadsTest, DSL006_AReadInARuleCounts) {
    write("firmware/jolt.build", "task firmware {\n  use rule.board\n}\n");
    auto before = fingerprints("firmware");
    configure("amd64", "stm32h7");
    auto after = fingerprints("firmware");
    ASSERT_EQ(after.size(), before.size());
    EXPECT_NE(after, before);
}

TEST_F(ConfigReadsTest, DSL006_AReadInAClassCounts) {
    write("build/rules/fw.classes", R"(class fw {
  param board: string = config.board
  task ${name}.fw {
    use rule.plain
    plain.defines = ["BOARD_${board}"]
  }
}
)");
    write("net/jolt.build", "component net {\n  use class.fw\n}\n");
    auto before = fingerprints("net.fw");
    configure("amd64", "stm32h7");
    auto after = fingerprints("net.fw");
    ASSERT_EQ(after.size(), before.size());
    EXPECT_NE(after, before);
}

TEST_F(ConfigReadsTest, DSL013_S09_OnlyTheMatchedCasesReadsAreRecorded) {
    write("fw/jolt.build", R"(task fw {
  use rule.plain
  switch config.os {
    case "none" { plain.defines += ["BOARD_${config.board}"] }
    default {
    }
  }
}
)");
    auto before = fingerprints("fw");
    configure("amd64", "y");
    EXPECT_EQ(fingerprints("fw"), before);
}
