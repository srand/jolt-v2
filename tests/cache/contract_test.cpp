// contracts/cache.proto, as generated at build time by protoc and
// protoc-gen-gopp (ADR-0010): its services exist under the names of the
// contract, and its messages keep their fields through the wire format.
// FileEntry.size is Size_: protoc-gen-gopp gives a field that would collide
// with a method of the messages (Size()) an underscore, as protoc-gen-go
// does.
#include "cache.pb.hpp"
#include "cache_grpc.pb.hpp"

#include <gopp/proto.hpp>

#include <gtest/gtest.h>

#include <set>
#include <string>

namespace pb = jolt::cache::v1;

namespace {

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}

std::string str(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

std::set<std::string> methodsOf(const gopp::grpc::ServiceDesc& d) {
    std::set<std::string> out;
    for (const auto& m : d.Methods) out.insert(std::string(m.MethodName));
    for (const auto& s : d.Streams) out.insert(std::string(s.StreamName));
    return out;
}

}  // namespace

TEST(ContractCACHE002, TheCacheServicesHaveTheContractsNames) {
    EXPECT_EQ(std::string(pb::Cache_ServiceDesc.ServiceName), "jolt.cache.v1.Cache");
    EXPECT_EQ(std::string(pb::ObjectStore_ServiceDesc.ServiceName), "jolt.cache.v1.ObjectStore");
    EXPECT_EQ(pb::Cache_Lookup_FullMethodName, "/jolt.cache.v1.Cache/Lookup");
    EXPECT_EQ(pb::ObjectStore_FindMissing_FullMethodName, "/jolt.cache.v1.ObjectStore/FindMissing");
    EXPECT_EQ(methodsOf(pb::Cache_ServiceDesc),
              (std::set<std::string>{"Lookup", "RenewHolds", "ReleaseHolds", "GetArtifact", "PutArtifact", "GetIncludeRecords",
                                     "AddIncludeRecords"}));
    EXPECT_EQ(methodsOf(pb::ObjectStore_ServiceDesc),
              (std::set<std::string>{"FindMissing", "PutObjects", "WriteObject", "GetObjects", "ReadObject"}));
    // Large objects are streamed: WriteObject from the client, ReadObject
    // from the server.
    ASSERT_EQ(pb::ObjectStore_ServiceDesc.Streams.size(), 2u);
    for (const auto& s : pb::ObjectStore_ServiceDesc.Streams) {
        if (std::string(s.StreamName) == "WriteObject") {
            EXPECT_TRUE(s.ClientStreams);
            EXPECT_FALSE(s.ServerStreams);
        } else {
            EXPECT_EQ(std::string(s.StreamName), "ReadObject");
            EXPECT_FALSE(s.ClientStreams);
            EXPECT_TRUE(s.ServerStreams);
        }
    }
}

TEST(ContractCACHE002, AnArtifactManifestSurvivesTheWireFormat) {
    pb::PutArtifactRequest r;
    r.Fingerprint = bytes(std::string(32, '\x7f'));
    auto f = gopp::make_ptr<pb::FileEntry>();
    f->Path = "lib/libnet.a";
    f->Size_ = 10ULL << 30;  // artifacts go up to 10 GB
    f->Executable = true;
    f->Hash = bytes(std::string(32, '\x01'));
    r.Files = gopp::append(std::move(r.Files), f);
    r.Output = bytes(std::string(32, '\x02'));
    r.OutputSize = 42;

    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    EXPECT_EQ(r.Size(), static_cast<int>(wire.size()));
    pb::PutArtifactRequest back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    EXPECT_EQ(str(back.Fingerprint), std::string(32, '\x7f'));
    ASSERT_EQ(back.Files.size(), 1u);
    EXPECT_EQ(std::string(back.Files[0]->Path), "lib/libnet.a");
    EXPECT_EQ(back.Files[0]->Size_, 10ULL << 30);
    EXPECT_TRUE(back.Files[0]->Executable);
    EXPECT_EQ(str(back.Files[0]->Hash), std::string(32, '\x01'));
    EXPECT_EQ(back.OutputSize, 42u);
}

// CACHE-004: a symbolic link is a FileEntry with link_target set and size,
// executable and hash unset, and a TreeEntry of KIND_SYMLINK with its
// target and no digest.
TEST(ContractCACHE004, ALinkSurvivesTheWireFormatAsAFileEntryWithItsTarget) {
    pb::PutArtifactRequest r;
    r.Fingerprint = bytes(std::string(32, '\x7f'));
    auto f = gopp::make_ptr<pb::FileEntry>();
    f->Path = "bin/busybox";
    f->Size_ = 7;
    f->Executable = true;
    f->Hash = bytes(std::string(32, '\x01'));
    r.Files = gopp::append(std::move(r.Files), f);
    auto l = gopp::make_ptr<pb::FileEntry>();
    l->Path = "bin/sh";
    l->LinkTarget = "busybox";
    r.Files = gopp::append(std::move(r.Files), l);

    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    pb::PutArtifactRequest back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Files.size(), 2u);
    EXPECT_EQ(std::string(back.Files[0]->LinkTarget), "");
    EXPECT_EQ(std::string(back.Files[1]->Path), "bin/sh");
    EXPECT_EQ(std::string(back.Files[1]->LinkTarget), "busybox");
    EXPECT_EQ(back.Files[1]->Size_, 0u);
    EXPECT_FALSE(back.Files[1]->Executable);
    EXPECT_EQ(back.Files[1]->Hash.size(), 0u);

    // Field 5 of FileEntry, as the contract numbers it: tag (5 << 3) | 2.
    pb::FileEntry only;
    only.LinkTarget = "busybox";
    auto [one, err2] = gopp::proto::Marshal(only);
    ASSERT_TRUE(err2 == nullptr);
    ASSERT_GE(one.size(), 2u);
    EXPECT_EQ(static_cast<unsigned>(one[0]), (5u << 3) | 2u);
    EXPECT_EQ(static_cast<unsigned>(one[1]), 7u);

    pb::TreeObject t;
    auto e = gopp::make_ptr<pb::TreeEntry>();
    e->Name = "sh";
    e->Kind = pb::TreeEntry_Kind::KIND_SYMLINK;
    e->Target = "busybox";
    t.Entries = gopp::append(std::move(t.Entries), e);
    auto [tw, terr] = gopp::proto::Marshal(t);
    ASSERT_TRUE(terr == nullptr);
    pb::TreeObject tb;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(tw.data(), tw.size()), tb) == nullptr);
    ASSERT_EQ(tb.Entries.size(), 1u);
    EXPECT_EQ(tb.Entries[0]->Kind, pb::TreeEntry_Kind::KIND_SYMLINK);
    EXPECT_EQ(std::string(tb.Entries[0]->Target), "busybox");
    EXPECT_EQ(tb.Entries[0]->Digest.size(), 0u);
}

TEST(ContractCACHE002, ATreeEntryKeepsItsKindAndSize) {
    pb::TreeObject t;
    auto e = gopp::make_ptr<pb::TreeEntry>();
    e->Name = "include";
    e->Kind = pb::TreeEntry_Kind::KIND_DIRECTORY;
    e->Digest = bytes(std::string(32, '\x03'));
    e->Size_ = 4096;
    e->Objects = 3;
    t.Entries = gopp::append(std::move(t.Entries), e);

    auto [wire, err] = gopp::proto::Marshal(t);
    ASSERT_TRUE(err == nullptr);
    pb::TreeObject back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Entries.size(), 1u);
    EXPECT_EQ(back.Entries[0]->Kind, pb::TreeEntry_Kind::KIND_DIRECTORY);
    EXPECT_EQ(back.Entries[0]->Size_, 4096u);
    EXPECT_EQ(back.Entries[0]->Objects, 3u);
}
