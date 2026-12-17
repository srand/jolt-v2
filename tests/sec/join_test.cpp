// Join strings (DIST-008 rule 6, SEC-001 rule 7): their encoding, and the
// errors of strings that aren't well-formed, which never repeat the string.
#include "sec/join.hpp"

#include <gopp/encoding/base64.hpp>

#include <gtest/gtest.h>

using namespace jolt::sec;

namespace {

JoinString example(Role role = Role::worker) {
    JoinString j;
    j.role = role;
    j.scheduler_url = "https://10.0.0.5:9091";
    j.cache_url = "https://10.0.0.5:9090";
    for (std::size_t k = 0; k < j.ca_hash.size(); ++k) j.ca_hash[k] = static_cast<std::uint8_t>(k);
    j.secret = NewJoinSecret();
    return j;
}

std::string encodeRaw(std::string_view raw) {
    return std::string(JoinPrefix) + std::string(gopp::base64::RawURLEncoding.EncodeToString(gopp::as_bytes(raw)).view());
}

}  // namespace

TEST(JoinDIST008, AJoinStringCarriesItsVersionRoleUrlsCaHashAndSecret) {
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        JoinString j = example(r);
        std::string s = EncodeJoinString(j);
        EXPECT_TRUE(s.starts_with("jolt_join_")) << s;
        EXPECT_EQ(s.find('='), std::string::npos);  // no padding
        auto back = ParseJoinString(s);
        ASSERT_TRUE(std::holds_alternative<JoinString>(back)) << std::get<std::string>(back);
        const auto& b = std::get<JoinString>(back);
        EXPECT_EQ(b.role, r);
        EXPECT_EQ(b.scheduler_url, j.scheduler_url);
        EXPECT_EQ(b.cache_url, j.cache_url);
        EXPECT_EQ(b.ca_hash, j.ca_hash);
        EXPECT_EQ(b.secret, j.secret);
    }
    // Version 1, then the role.
    std::string s = EncodeJoinString(example(Role::ci));
    auto [raw, err] = gopp::base64::RawURLEncoding.DecodeString(std::string_view(s).substr(JoinPrefix.size()));
    ASSERT_FALSE(err);
    EXPECT_EQ(raw[0], 1);
    EXPECT_EQ(raw[1], 1);
    // The role bytes: 0 developer, 1 ci, 2 worker, 3 inspect.
    int want = 0;
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        std::string e = EncodeJoinString(example(r));
        auto [b, berr] = gopp::base64::RawURLEncoding.DecodeString(std::string_view(e).substr(JoinPrefix.size()));
        ASSERT_FALSE(berr);
        EXPECT_EQ(b[1], want++) << RoleName(r);
    }
}

TEST(JoinDIST008, JoinSecretsAre256RandomBits) {
    std::string a = NewJoinSecret(), b = NewJoinSecret();
    EXPECT_EQ(a.size(), 32u);
    EXPECT_NE(a, b);
}

TEST(JoinDIST008, S08_AStringThatIsntAWellFormedJoinStringIsRefusedWithoutRepeatingIt) {
    std::string good = EncodeJoinString(example());
    std::string body = good.substr(JoinPrefix.size());
    std::vector<std::string> bad = {
        "jolt_join_not-base64!",
        "jolt_AbC123",
        "jolt_join_",
        good.substr(0, good.size() - 5),  // cut short
        good + "AAAA",                    // bytes after the secret
        encodeRaw(std::string("\x02\x00", 2)),  // version 2
        encodeRaw(std::string("\x01\x07", 2)),  // an unknown role
        encodeRaw(std::string("\x01\x04", 2)),  // the first role byte after inspect
    };
    for (const auto& s : bad) {
        auto r = ParseJoinString(s);
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << s;
        const auto& why = std::get<std::string>(r);
        EXPECT_FALSE(why.empty());
        // Never the string or a part of its body.
        if (s.size() > JoinPrefix.size() + 3) {
            EXPECT_EQ(why.find(s.substr(JoinPrefix.size(), 4)), std::string::npos) << why;
        }
        EXPECT_EQ(why.find(s), std::string::npos) << why;
    }
    EXPECT_NE(std::get<std::string>(ParseJoinString(encodeRaw(std::string("\x02\x00", 2)))).find("its format version is 2"), std::string::npos);
}
