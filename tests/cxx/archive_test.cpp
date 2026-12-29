#include "cxx/archive.hpp"

#include <gtest/gtest.h>

#include <format>
#include <string>

namespace {

// A member as Apple's ar writes it, its name before its content.
std::string member(const std::string& name, long date, int uid, const std::string& mode, const std::string& data) {
    std::string s = std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", "#1/" + std::to_string(name.size()), date, uid, 20, mode, name.size() + data.size()) + name + data;
    if ((name.size() + data.size()) % 2) s += '\n';
    return s;
}

}  // namespace

TEST(Archive, CXX004_R13_WithoutTimesOwnersAndModes) {
    const std::string magic = "!<arch>\n";
    std::string a = magic + member("__.SYMDEF", 1798580743, 501, "100644", "syms") + member("lib.cpp.o", 1798580736, 501, "100600", "0123"),
                b = magic + member("__.SYMDEF", 5, 1000, "100644", "syms") + member("lib.cpp.o", 6, 0, "100755", "0123");
    EXPECT_TRUE(jolt::cxx::SettleArchive(a));
    EXPECT_TRUE(jolt::cxx::SettleArchive(b));
    EXPECT_EQ(a, b);
    EXPECT_NE(a.find("#1/9            0           0     0     100644  13        `\nlib.cpp.o0123"), std::string::npos) << a;
    EXPECT_FALSE(jolt::cxx::SettleArchive(a));
    for (const std::string& s : {std::string("text"), magic, a.substr(0, a.size() - 9), magic + "short"}) {
        std::string t = s;
        EXPECT_FALSE(jolt::cxx::SettleArchive(t));
        EXPECT_EQ(t, s);
    }
}
