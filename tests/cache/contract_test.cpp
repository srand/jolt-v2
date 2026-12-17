// contracts/cache.proto, as generated at build time by protoc and
// protoc-gen-gopp (ADR-0010): its services exist under the names of the
// contract, and its messages keep their fields through the wire format.
// FileEntry.size is Size_: protoc-gen-gopp gives a field that would collide
// with a method of the messages (Size()) an underscore, as protoc-gen-go
// does.
//
// The include records of IDENT-002 are checked against the real shared
// cache server in process, written and read by the real client
// (cache::SharedCache, as builds and workers use it) and by the generated
// stubs.
#include "cache/client.hpp"
#include "cache/local.hpp"
#include "cache/remote.hpp"
#include "cache/testserver.hpp"
#include "ident/hash.hpp"
#include "ident/nix.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"

#include "cache.pb.hpp"
#include "cache_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>

#include <gtest/gtest.h>

#include <algorithm>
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
                                     "AddIncludeRecords", "GetNixPaths", "PutNixPaths", "PutSessionArtifact", "GetSessionArtifact"}));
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

// ---------------------------------------------------------------------------
// IDENT-002: include records (Cache.GetIncludeRecords, Cache.AddIncludeRecords
// and LookupEntry.include_match)
// ---------------------------------------------------------------------------

namespace {

namespace certs = jolt::testing::certs;
namespace codes = gopp::grpc::codes;
using jolt::ident::Digest;
using jolt::ident::HashBytes;
using jolt::ident::ReadHeader;

gopp::slice<gopp::byte> raw(const Digest& d) { return bytes(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())); }
std::string raw32(const Digest& d) { return std::string(reinterpret_cast<const char*>(d.data()), d.size()); }

Digest base(std::uint8_t n) {
    Digest d{};
    d.fill(n);
    return d;
}

// The generated stubs of contracts/cache.proto over TLS, with token (none
// if empty), as a client of another implementation would call them.
struct Stubs {
    gopp::ptr<gopp::grpc::ClientConn> cc;
    gopp::ptr<pb::CacheClient> cache;
    std::vector<gopp::context::CancelFunc> cancels;
    Stubs(const std::string& addr, const std::string& token) {
        auto cfg = std::get<gopp::tls::Config>(jolt::sec::ClientTLS(certs::Ca1));
        auto creds = gopp::grpc::credentials::NewTLS(cfg);
        auto [c, err] = token.empty() ? gopp::grpc::NewClient(addr, {gopp::grpc::WithTransportCredentials(creds)})
                                      : gopp::grpc::NewClient(addr, {gopp::grpc::WithTransportCredentials(creds),
                                                                     gopp::grpc::WithPerRPCCredentials(jolt::sec::BearerCredentials(token))});
        EXPECT_FALSE(err) << err;
        cc = c;
        cache = pb::NewCacheClient(cc);
    }
    ~Stubs() {
        for (auto& c : cancels) c();
        cc->Close();
    }
    gopp::ptr<gopp::context::Context> ctx() {
        auto [c, cancel] = gopp::context::WithTimeout(gopp::context::Background(), std::chrono::seconds(30));
        cancels.push_back(cancel);
        return c;
    }
};

codes::Code codeOf(const gopp::error& err) { return gopp::grpc::status::Code(err); }
std::string messageOf(const gopp::error& err) { return std::string(gopp::grpc::status::Convert(err)->Message().view()); }

gopp::ptr<pb::NewIncludeRecord> newRecord(const Digest& b, const std::vector<ReadHeader>& headers) {
    auto r = gopp::make_ptr<pb::NewIncludeRecord>();
    r->BaseFingerprint = raw(b);
    for (const auto& h : headers) {
        auto m = gopp::make_ptr<pb::ReadHeader>();
        m->Path = h.path;
        m->Hash = raw(h.hash);
        r->Headers = gopp::append(std::move(r->Headers), m);
    }
    return r;
}

class ContractIDENT002 : public ::testing::Test {
protected:
    std::string dir;
    std::unique_ptr<jolt::testing::TestCacheServer> server;
    void SetUp() override {
        dir = gopp::filepath::Join(gopp::os::TempDir(), "jolt-contract-" + std::to_string(gopp::os::Getpid()) + "-" +
                                                          ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)gopp::os::RemoveAll(dir);
        (void)gopp::os::MkdirAll(dir, 0777);
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        server = std::make_unique<jolt::testing::TestCacheServer>(gopp::filepath::Join(dir, "server").str());
        server->Start();
    }
    void TearDown() override {
        server.reset();
        (void)gopp::os::RemoveAll(dir);
    }
};

}  // namespace

TEST_F(ContractIDENT002, TheIncludeRecordMessagesHaveTheContractsFieldNumbers) {
    // NewIncludeRecord: base_fingerprint = 1, headers = 2; ReadHeader: path
    // = 1, hash = 2; IncludeRecord: id = 1, headers = 2; IncludeMatch:
    // base_fingerprint = 1, record_id = 2; LookupEntry.include_match = 2;
    // GetIncludeRecordsRequest.base_fingerprint = 1. Each is length-delimited.
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::NewIncludeRecord n;
    n.BaseFingerprint = raw(base(1));
    EXPECT_EQ(tag(n), (1u << 3) | 2u);
    pb::NewIncludeRecord nh;
    nh.Headers = gopp::append(std::move(nh.Headers), gopp::make_ptr<pb::ReadHeader>());
    EXPECT_EQ(tag(nh), (2u << 3) | 2u);
    pb::ReadHeader hp;
    hp.Path = "a.h";
    EXPECT_EQ(tag(hp), (1u << 3) | 2u);
    pb::ReadHeader hh;
    hh.Hash = raw(base(2));
    EXPECT_EQ(tag(hh), (2u << 3) | 2u);
    pb::IncludeRecord ri;
    ri.Id = raw(base(3));
    EXPECT_EQ(tag(ri), (1u << 3) | 2u);
    pb::IncludeRecord rh;
    rh.Headers = gopp::append(std::move(rh.Headers), gopp::make_ptr<pb::ReadHeader>());
    EXPECT_EQ(tag(rh), (2u << 3) | 2u);
    pb::IncludeMatch mb;
    mb.BaseFingerprint = raw(base(4));
    EXPECT_EQ(tag(mb), (1u << 3) | 2u);
    pb::IncludeMatch mr;
    mr.RecordId = raw(base(5));
    EXPECT_EQ(tag(mr), (2u << 3) | 2u);
    pb::LookupEntry le;
    le.IncludeMatch = gopp::make_ptr<pb::IncludeMatch>();
    EXPECT_EQ(tag(le), (2u << 3) | 2u);
    pb::GetIncludeRecordsRequest g;
    g.BaseFingerprint = raw(base(6));
    EXPECT_EQ(tag(g), (1u << 3) | 2u);
}

TEST_F(ContractIDENT002, AnIncludeRecordRoundTripsFieldByField) {
    // A worker's compile adds its record through the client, its headers in
    // the order the compiler reported them; the server keeps them sorted by
    // path, with the id it computes: the BLAKE3 of the sorted headers.
    auto opened = jolt::cache::LocalCache::Open(gopp::filepath::Join(dir, "local").str());
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened));
    auto lc = std::move(std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened));
    jolt::cache::SharedCacheOptions o;
    o.url = server->Url();
    o.ca_pem = std::string(certs::Ca1);
    o.token = server->Token(jolt::sec::Role::worker);
    o.local = lc.get();
    o.print = [](const std::string&) {};
    const std::vector<ReadHeader> read = {{"inc/z.h", HashBytes("z")}, {"inc/a.h", HashBytes("a")}, {"gen/m.h", HashBytes("m")}};
    const std::vector<ReadHeader> sorted = {read[2], read[1], read[0]};
    {
        auto sc = jolt::cache::SharedCache::Open(o);
        sc->UploadIncludeRecord("lib cxx.compile lib/a.o", base(7), read);
        sc->Finish();
    }
    const Digest id = jolt::cache::IncludeRecordId(sorted);

    // On the wire, through the generated stub.
    Stubs s(server->Addr(), server->Token(jolt::sec::Role::developer));
    pb::GetIncludeRecordsRequest req;
    req.BaseFingerprint = raw(base(7));
    auto [res, err] = s.cache->GetIncludeRecords(s.ctx(), req);
    ASSERT_FALSE(err) << err;
    ASSERT_EQ(res->Records.size(), 1u);
    const auto& rec = *res->Records[0];
    EXPECT_EQ(rec.Id.size(), 32u);
    EXPECT_EQ(str(rec.Id), raw32(id));
    ASSERT_EQ(rec.Headers.size(), 3u);
    for (std::size_t k = 0; k < sorted.size(); ++k) {
        EXPECT_EQ(std::string(rec.Headers[k]->Path.view()), sorted[k].path) << k;
        EXPECT_EQ(rec.Headers[k]->Hash.size(), 32u) << k;
        EXPECT_EQ(str(rec.Headers[k]->Hash), raw32(sorted[k].hash)) << k;
    }

    // And as a build's lookup reads it, through the client.
    auto dev = o;
    dev.token = server->Token(jolt::sec::Role::developer);
    auto sc = jolt::cache::SharedCache::Open(dev);
    auto got = sc->IncludeRecords(base(7));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].id, id);
    EXPECT_EQ(got[0].headers, sorted);
    EXPECT_TRUE(sc->IncludeRecords(base(8)).empty());  // another base fingerprint has none
    sc->Finish();
}

TEST_F(ContractIDENT002, RecordsComeMostRecentlyAddedOrMatchedFirstAtMostSixteen) {
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    auto header = [](int k) { return std::vector<ReadHeader>{{"h.h", HashBytes("v" + std::to_string(k))}}; };
    auto hashOf = [&](int k) { return raw32(header(k)[0].hash); };
    auto get = [&] {
        pb::GetIncludeRecordsRequest r;
        r.BaseFingerprint = raw(base(9));
        auto [res, err] = ci.cache->GetIncludeRecords(ci.ctx(), r);
        EXPECT_FALSE(err) << err;
        std::vector<std::string> out;  // the hash of each record's one header, in order
        if (res) {
            for (const auto& rec : res->Records) out.push_back(str(rec->Headers[0]->Hash));
        }
        return out;
    };

    // 17 records in one batch, each added first: the 17th drops the first.
    pb::AddIncludeRecordsRequest add;
    for (int k = 0; k < 17; ++k) add.Records = gopp::append(std::move(add.Records), newRecord(base(9), header(k)));
    ASSERT_FALSE(ci.cache->AddIncludeRecords(ci.ctx(), add).second);
    auto order = get();
    ASSERT_EQ(order.size(), 16u);
    EXPECT_EQ(order.front(), hashOf(16));
    EXPECT_EQ(order.back(), hashOf(1));
    EXPECT_EQ(std::find(order.begin(), order.end(), hashOf(0)), order.end());

    // An equal record moves first instead of being added again.
    pb::AddIncludeRecordsRequest again;
    again.Records = gopp::append(std::move(again.Records), newRecord(base(9), header(5)));
    ASSERT_FALSE(ci.cache->AddIncludeRecords(ci.ctx(), again).second);
    order = get();
    ASSERT_EQ(order.size(), 16u);
    EXPECT_EQ(order.front(), hashOf(5));
    EXPECT_EQ(std::count(order.begin(), order.end(), hashOf(5)), 1);

    // A lookup that names a record (LookupEntry.include_match) makes it
    // count as matched: it moves first.
    pb::LookupRequest look;
    look.BuildId = bytes(std::string(16, 'b'));
    auto entry = gopp::make_ptr<pb::LookupEntry>();
    entry->Fingerprint = raw(base(10));
    entry->IncludeMatch = gopp::make_ptr<pb::IncludeMatch>();
    entry->IncludeMatch->BaseFingerprint = raw(base(9));
    entry->IncludeMatch->RecordId = raw(jolt::cache::IncludeRecordId(header(9)));
    look.Entries = gopp::append(std::move(look.Entries), entry);
    auto [lr, le] = ci.cache->Lookup(ci.ctx(), look);
    ASSERT_FALSE(le) << le;
    ASSERT_EQ(lr->Hit.size(), 1u);
    EXPECT_FALSE(lr->Hit[0]);  // no artifact under that fingerprint
    order = get();
    ASSERT_EQ(order.size(), 16u);
    EXPECT_EQ(order.front(), hashOf(9));
}

TEST_F(ContractIDENT002, TheServerChecksIncludeRecordRequests) {
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    auto addOne = [](Stubs& s, gopp::ptr<pb::NewIncludeRecord> r) {
        pb::AddIncludeRecordsRequest a;
        a.Records = gopp::append(std::move(a.Records), r);
        return s.cache->AddIncludeRecords(s.ctx(), a).second;
    };
    const std::vector<ReadHeader> ok = {{"a.h", HashBytes("a")}};

    // INVALID_ARGUMENT: a fingerprint or digest that isn't 32 bytes.
    auto shortBase = newRecord(base(11), ok);
    shortBase->BaseFingerprint = bytes(std::string(31, 'x'));
    EXPECT_EQ(codeOf(addOne(ci, shortBase)), codes::InvalidArgument);
    auto shortHash = newRecord(base(11), ok);
    shortHash->Headers[0]->Hash = bytes(std::string(31, 'x'));
    EXPECT_EQ(codeOf(addOne(ci, shortHash)), codes::InvalidArgument);
    pb::GetIncludeRecordsRequest badGet;
    badGet.BaseFingerprint = bytes(std::string(33, 'x'));
    EXPECT_EQ(codeOf(ci.cache->GetIncludeRecords(ci.ctx(), badGet).second), codes::InvalidArgument);
    pb::LookupRequest look;
    look.BuildId = bytes(std::string(16, 'b'));
    auto entry = gopp::make_ptr<pb::LookupEntry>();
    entry->Fingerprint = raw(base(12));
    entry->IncludeMatch = gopp::make_ptr<pb::IncludeMatch>();
    entry->IncludeMatch->BaseFingerprint = raw(base(11));
    entry->IncludeMatch->RecordId = bytes(std::string(16, 'x'));
    look.Entries = gopp::append(std::move(look.Entries), entry);
    EXPECT_EQ(codeOf(ci.cache->Lookup(ci.ctx(), look).second), codes::InvalidArgument);
    // None of the refused records was stored.
    pb::GetIncludeRecordsRequest get;
    get.BaseFingerprint = raw(base(11));
    auto [none, nerr] = ci.cache->GetIncludeRecords(ci.ctx(), get);
    ASSERT_FALSE(nerr) << nerr;
    EXPECT_EQ(none->Records.size(), 0u);

    // A batch is at most 1024 records: 1024 pass, 1025 are INVALID_ARGUMENT.
    pb::AddIncludeRecordsRequest full;
    for (int k = 0; k < 1024; ++k) full.Records = gopp::append(std::move(full.Records), newRecord(base(13), ok));
    EXPECT_FALSE(ci.cache->AddIncludeRecords(ci.ctx(), full).second);
    full.Records = gopp::append(std::move(full.Records), newRecord(base(13), ok));
    EXPECT_EQ(codeOf(ci.cache->AddIncludeRecords(ci.ctx(), full).second), codes::InvalidArgument);

    // AddIncludeRecords is a write: a developer token may read records but
    // not add them (PERMISSION_DENIED, naming the role).
    Stubs dev(server->Addr(), server->Token(jolt::sec::Role::developer));
    auto denied = addOne(dev, newRecord(base(14), ok));
    EXPECT_EQ(codeOf(denied), codes::PermissionDenied);
    EXPECT_NE(messageOf(denied).find("developer"), std::string::npos) << messageOf(denied);
    EXPECT_NE(messageOf(denied).find("can't write"), std::string::npos) << messageOf(denied);
    EXPECT_FALSE(dev.cache->GetIncludeRecords(dev.ctx(), get).second);
    // Without a token, neither (UNAUTHENTICATED).
    Stubs anon(server->Addr(), "");
    EXPECT_EQ(codeOf(addOne(anon, newRecord(base(14), ok))), codes::Unauthenticated);
    EXPECT_EQ(codeOf(anon.cache->GetIncludeRecords(anon.ctx(), get).second), codes::Unauthenticated);
}

// ------------------------------------------------------------ CACHE-005

namespace {

// The real server in process, called through the generated stubs.
class ContractCACHE005 : public ContractIDENT002 {
protected:
    static gopp::ptr<pb::FileEntry> emptyDir(const std::string& path) {
        auto f = gopp::make_ptr<pb::FileEntry>();
        f->Path = path;
        f->Directory = true;
        return f;
    }
};

}  // namespace

// An empty directory is a FileEntry with directory set (field 6) and size,
// executable, hash and link_target unset.
TEST_F(ContractCACHE005, AnEmptyDirectorySurvivesTheWireFormatAsAFileEntryWithDirectorySet) {
    pb::PutArtifactRequest r;
    r.Fingerprint = bytes(std::string(32, '\x7e'));
    auto f = gopp::make_ptr<pb::FileEntry>();
    f->Path = "bin/busybox";
    f->Size_ = 7;
    f->Hash = bytes(std::string(32, '\x01'));
    r.Files = gopp::append(std::move(r.Files), f);
    r.Files = gopp::append(std::move(r.Files), emptyDir("tmp"));

    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    pb::PutArtifactRequest back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Files.size(), 2u);
    EXPECT_FALSE(back.Files[0]->Directory);
    EXPECT_EQ(std::string(back.Files[1]->Path), "tmp");
    EXPECT_TRUE(back.Files[1]->Directory);
    EXPECT_EQ(back.Files[1]->Size_, 0u);
    EXPECT_FALSE(back.Files[1]->Executable);
    EXPECT_EQ(back.Files[1]->Hash.size(), 0u);
    EXPECT_EQ(std::string(back.Files[1]->LinkTarget), "");

    // Field 6 of FileEntry, as the contract numbers it: a bool, tag
    // (6 << 3) | 0, value 1.
    pb::FileEntry only;
    only.Directory = true;
    auto [one, err2] = gopp::proto::Marshal(only);
    ASSERT_TRUE(err2 == nullptr);
    ASSERT_EQ(one.size(), 2u);
    EXPECT_EQ(static_cast<unsigned>(one[0]), 6u << 3);
    EXPECT_EQ(static_cast<unsigned>(one[1]), 1u);
}

TEST_F(ContractCACHE005, TheServerKeepsAnEmptyDirectoryAndGivesItBackWithItsPathAlone) {
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    pb::PutArtifactRequest put;
    put.Fingerprint = raw(base(21));
    put.Files = gopp::append(std::move(put.Files), emptyDir("tmp"));
    put.Files = gopp::append(std::move(put.Files), emptyDir("usr/lib"));
    auto [res, err] = ci.cache->PutArtifact(ci.ctx(), put);
    ASSERT_FALSE(err) << err;
    EXPECT_FALSE(res->AlreadyPresent);

    pb::GetArtifactRequest get;
    get.Fingerprint = raw(base(21));
    auto [a, gerr] = ci.cache->GetArtifact(ci.ctx(), get);
    ASSERT_FALSE(gerr) << gerr;
    ASSERT_EQ(a->Files.size(), 2u);
    for (std::size_t k = 0; k < 2; ++k) {
        EXPECT_EQ(std::string(a->Files[k]->Path), k == 0 ? "tmp" : "usr/lib");
        EXPECT_TRUE(a->Files[k]->Directory);
        EXPECT_EQ(a->Files[k]->Size_, 0u);
        EXPECT_FALSE(a->Files[k]->Executable);
        EXPECT_EQ(a->Files[k]->Hash.size(), 0u);
        EXPECT_EQ(std::string(a->Files[k]->LinkTarget), "");
    }
    EXPECT_EQ(a->Root.size(), 32u);
}

// CACHE-005 rule 6 and PutArtifactRequest: an empty directory has a path
// and nothing else, a unique path, and no entry of the upload below it;
// one that doesn't makes the whole upload INVALID_ARGUMENT.
TEST_F(ContractCACHE005, TheServerRefusesTheWholeUploadForAnInvalidEmptyDirectory) {
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    auto withFiles = [&](std::uint8_t n, std::vector<gopp::ptr<pb::FileEntry>> files) {
        pb::PutArtifactRequest put;
        put.Fingerprint = raw(base(n));
        for (auto& f : files) put.Files = gopp::append(std::move(put.Files), f);
        return ci.cache->PutArtifact(ci.ctx(), put).second;
    };
    auto file = [](const std::string& path) {
        auto f = gopp::make_ptr<pb::FileEntry>();
        f->Path = path;
        f->Size_ = 1;
        f->Hash = raw(HashBytes("x"));
        return f;
    };
    auto sized = emptyDir("proc");
    sized->Size_ = 1;
    auto executable = emptyDir("proc");
    executable->Executable = true;
    auto hashed = emptyDir("proc");
    hashed->Hash = raw(HashBytes("x"));
    auto linked = emptyDir("proc");
    linked->LinkTarget = "tmp";
    struct Case {
        std::vector<gopp::ptr<pb::FileEntry>> files;
        std::string why;
    };
    for (const auto& c : std::vector<Case>{
             {{emptyDir("tmp"), file("tmp/x")}, "\"tmp\""},  // S06
             {{emptyDir("tmp"), emptyDir("tmp/y")}, "\"tmp\""},
             {{sized}, "\"proc\""},
             {{executable}, "\"proc\""},
             {{hashed}, "\"proc\""},
             {{linked}, "\"proc\""},
             {{emptyDir("tmp"), emptyDir("tmp")}, "listed twice"},
             {{emptyDir("")}, "isn't a valid path"},
             {{emptyDir("../tmp")}, "isn't a valid path"},
         }) {
        auto e = withFiles(22, c.files);
        ASSERT_EQ(codeOf(e), codes::InvalidArgument) << c.why;
        EXPECT_NE(messageOf(e).find(c.why), std::string::npos) << messageOf(e);
    }
    // None of them was kept.
    pb::GetArtifactRequest get;
    get.Fingerprint = raw(base(22));
    EXPECT_EQ(codeOf(ci.cache->GetArtifact(ci.ctx(), get).second), codes::NotFound);
}

// ------------------------------------------------------------ DIST-005

namespace {

// The real server in process: Nix store paths, whose NARs the real client
// puts in the object store, through the generated stubs.
class ContractCacheDIST005 : public ContractIDENT002 {
protected:
    static std::string storePath(char c, const std::string& name) { return std::string(32, c) + "-" + name; }
    static std::string narHash(const std::string& nar) {
        jolt::ident::NarHasher h;
        h.Write(nar);
        return h.Final();
    }
    static gopp::ptr<pb::NixPath> nixPath(const std::string& name, const std::string& nar, const std::vector<std::string>& refs = {}) {
        auto p = gopp::make_ptr<pb::NixPath>();
        p->Name = name;
        p->NarObject = raw(HashBytes(nar));
        p->NarHash = narHash(nar);
        p->NarSize = nar.size();
        for (const auto& r : refs) p->References = gopp::append(std::move(p->References), gopp::string(r));
        return p;
    }
    // Puts NARs in the object store with a ci token.
    void putNars(const std::vector<std::string>& nars) {
        auto c = jolt::cache::Client::Dial({server->Url(), std::string(certs::Ca1), server->Token(jolt::sec::Role::ci)});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(c));
        std::vector<jolt::cache::Object> objects;
        for (const auto& n : nars) objects.push_back(jolt::cache::Object{HashBytes(n), jolt::cache::ObjectKind::file, n});
        jolt::cache::BuildId b{};
        b.fill(7);
        auto e = std::get<std::unique_ptr<jolt::cache::Client>>(c)->PutObjects(b, objects);
        ASSERT_FALSE(e) << e.String();
    }
    static gopp::error put(Stubs& s, const std::vector<gopp::ptr<pb::NixPath>>& paths) {
        pb::PutNixPathsRequest r;
        for (const auto& p : paths) r.Paths = gopp::append(std::move(r.Paths), p);
        return s.cache->PutNixPaths(s.ctx(), r).second;
    }
    static std::vector<std::string> names(Stubs& s, const std::vector<std::string>& want) {
        pb::GetNixPathsRequest r;
        for (const auto& n : want) r.Names = gopp::append(std::move(r.Names), gopp::string(n));
        auto [res, err] = s.cache->GetNixPaths(s.ctx(), r);
        EXPECT_FALSE(err) << err;
        std::vector<std::string> out;
        if (res) {
            for (const auto& p : res->Paths) out.emplace_back(p->Name.view());
        }
        return out;
    }
};

}  // namespace

TEST_F(ContractCacheDIST005, TheNixPathMessagesHaveTheContractsFieldNumbers) {
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::NixPath n;
    n.Name = "x";
    EXPECT_EQ(tag(n), (1u << 3) | 2u);
    pb::NixPath o;
    o.NarObject = raw(base(1));
    EXPECT_EQ(tag(o), (2u << 3) | 2u);
    pb::NixPath h;
    h.NarHash = "sha256:x";
    EXPECT_EQ(tag(h), (3u << 3) | 2u);
    pb::NixPath s;
    s.NarSize = 5;
    EXPECT_EQ(tag(s), (4u << 3) | 0u);
    pb::NixPath r;
    r.References = gopp::append(std::move(r.References), gopp::string("y"));
    EXPECT_EQ(tag(r), (5u << 3) | 2u);
    pb::GetNixPathsRequest g;
    g.Names = gopp::append(std::move(g.Names), gopp::string("x"));
    EXPECT_EQ(tag(g), (1u << 3) | 2u);
    pb::GetNixPathsResponse gr;
    gr.Paths = gopp::append(std::move(gr.Paths), gopp::make_ptr<pb::NixPath>());
    EXPECT_EQ(tag(gr), (1u << 3) | 2u);
    pb::PutNixPathsRequest p;
    p.Paths = gopp::append(std::move(p.Paths), gopp::make_ptr<pb::NixPath>());
    EXPECT_EQ(tag(p), (1u << 3) | 2u);
    EXPECT_EQ(pb::Cache_GetNixPaths_FullMethodName, "/jolt.cache.v1.Cache/GetNixPaths");
    EXPECT_EQ(pb::Cache_PutNixPaths_FullMethodName, "/jolt.cache.v1.Cache/PutNixPaths");
}

TEST_F(ContractCacheDIST005, S18_ANixPathRoundTripsFieldByFieldAndAbsentOnesAreLeftOut) {
    const std::string a = storePath('a', "joltpkgs-host-tools"), b = storePath('b', "zlib-1.3"), absent = storePath('c', "absent");
    putNars({"nar of a", "nar of b"});
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    ASSERT_FALSE(put(ci, {nixPath(b, "nar of b"), nixPath(a, "nar of a", {b, a})}));
    // Any role reads them: sorted by name, absent ones left out.
    Stubs dev(server->Addr(), server->Token(jolt::sec::Role::developer));
    pb::GetNixPathsRequest r;
    for (const auto& n : {absent, b, a}) r.Names = gopp::append(std::move(r.Names), gopp::string(n));
    auto [res, err] = dev.cache->GetNixPaths(dev.ctx(), r);
    ASSERT_FALSE(err) << err;
    ASSERT_EQ(res->Paths.size(), 2u);
    const auto& p = *res->Paths[0];
    EXPECT_EQ(std::string(p.Name.view()), a);
    EXPECT_EQ(str(p.NarObject), raw32(HashBytes("nar of a")));
    EXPECT_EQ(std::string(p.NarHash.view()), narHash("nar of a"));
    EXPECT_EQ(p.NarSize, std::string("nar of a").size());
    ASSERT_EQ(p.References.size(), 2u);
    EXPECT_EQ(std::string(p.References[0].view()), a);  // sorted
    EXPECT_EQ(std::string(p.References[1].view()), b);
    EXPECT_EQ(std::string(res->Paths[1]->Name.view()), b);
    // A worker token writes too.
    Stubs worker(server->Addr(), server->Token(jolt::sec::Role::worker));
    EXPECT_FALSE(put(worker, {nixPath(b, "nar of b")}));
}

TEST_F(ContractCacheDIST005, SecurityADeveloperTokenCantPutNixPaths) {
    const std::string a = storePath('a', "joltpkgs-host-tools");
    putNars({"nar of a"});
    Stubs dev(server->Addr(), server->Token(jolt::sec::Role::developer));
    auto denied = put(dev, {nixPath(a, "nar of a")});
    EXPECT_EQ(codeOf(denied), codes::PermissionDenied);
    EXPECT_NE(messageOf(denied).find("developer"), std::string::npos) << messageOf(denied);
    EXPECT_NE(messageOf(denied).find("can't write"), std::string::npos) << messageOf(denied);
    EXPECT_TRUE(names(dev, {a}).empty());
    // Without a token, neither reads nor writes (UNAUTHENTICATED).
    Stubs anon(server->Addr(), "");
    EXPECT_EQ(codeOf(put(anon, {nixPath(a, "nar of a")})), codes::Unauthenticated);
    pb::GetNixPathsRequest r;
    r.Names = gopp::append(std::move(r.Names), gopp::string(a));
    EXPECT_EQ(codeOf(anon.cache->GetNixPaths(anon.ctx(), r).second), codes::Unauthenticated);
}

TEST_F(ContractCacheDIST005, SecurityAMismatchingNarIsRefusedWithTheWholeRequest) {
    const std::string a = storePath('a', "joltpkgs-host-tools"), b = storePath('b', "zlib-1.3");
    putNars({"nar of a", "nar of b"});
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    // A NAR hash that isn't the NAR's: INVALID_ARGUMENT, and the good record
    // of the same request isn't kept either.
    auto bad = nixPath(b, "nar of b");
    bad->NarHash = narHash("another NAR");
    auto e = put(ci, {nixPath(a, "nar of a"), bad});
    EXPECT_EQ(codeOf(e), codes::InvalidArgument);
    EXPECT_NE(messageOf(e).find("NAR hash"), std::string::npos) << messageOf(e);
    EXPECT_TRUE(names(ci, {a, b}).empty());
    // Another size, a NAR object the store doesn't hold, a digest that isn't
    // 32 bytes, more than 1024 store paths: INVALID_ARGUMENT.
    auto size = nixPath(a, "nar of a");
    size->NarSize += 1;
    EXPECT_EQ(codeOf(put(ci, {size})), codes::InvalidArgument);
    EXPECT_EQ(codeOf(put(ci, {nixPath(a, "a NAR never uploaded")})), codes::InvalidArgument);
    auto digest = nixPath(a, "nar of a");
    digest->NarObject = bytes(std::string(31, 'x'));
    EXPECT_EQ(codeOf(put(ci, {digest})), codes::InvalidArgument);
    std::vector<gopp::ptr<pb::NixPath>> many(1025, nixPath(a, "nar of a"));
    EXPECT_EQ(codeOf(put(ci, many)), codes::InvalidArgument);
    EXPECT_TRUE(names(ci, {a, b}).empty());
}

// ------------------------------------------------------------ ENGINE-016

namespace {

// The real server in process: session artifacts, whose files the real
// client puts in the object store first, through the generated stubs.
class ContractCacheENGINE016 : public ContractCacheDIST005 {
protected:
    static gopp::slice<gopp::byte> build(char c) { return bytes(std::string(16, c)); }
    static gopp::ptr<pb::SessionArtifactKey> key(char b, const std::string& instance = "unittests@linux-amd64-gcc", const std::string& art = "junit") {
        auto k = gopp::make_ptr<pb::SessionArtifactKey>();
        k->BuildId = build(b);
        k->TaskInstance = instance;
        k->Artifact = art;
        return k;
    }
    static gopp::ptr<pb::FileEntry> file(const std::string& path, const std::string& content) {
        auto f = gopp::make_ptr<pb::FileEntry>();
        f->Path = path;
        f->Size_ = content.size();
        f->Hash = raw(HashBytes(content));
        return f;
    }
    static gopp::error putSession(Stubs& s, gopp::ptr<pb::SessionArtifactKey> k, const std::vector<gopp::ptr<pb::FileEntry>>& files,
                                  const std::string& job = "unittests@linux-amd64-gcc googletest.run lib.tests.xml") {
        pb::PutSessionArtifactRequest r;
        r.Key = std::move(k);
        r.Job = job;
        for (const auto& f : files) r.Files = gopp::append(std::move(r.Files), f);
        return s.cache->PutSessionArtifact(s.ctx(), r).second;
    }
    static std::pair<gopp::ptr<pb::SessionArtifact>, gopp::error> getSession(Stubs& s, gopp::ptr<pb::SessionArtifactKey> k) {
        pb::GetSessionArtifactRequest r;
        r.Key = std::move(k);
        return s.cache->GetSessionArtifact(s.ctx(), r);
    }
};

}  // namespace

TEST_F(ContractCacheENGINE016, TheSessionArtifactMessagesHaveTheContractsFieldNumbers) {
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::SessionArtifactKey b;
    b.BuildId = build(1);
    EXPECT_EQ(tag(b), (1u << 3) | 2u);
    pb::SessionArtifactKey t;
    t.TaskInstance = "x";
    EXPECT_EQ(tag(t), (2u << 3) | 2u);
    pb::SessionArtifactKey a;
    a.Artifact = "junit";
    EXPECT_EQ(tag(a), (3u << 3) | 2u);
    pb::PutSessionArtifactRequest k;
    k.Key = key('a');
    EXPECT_EQ(tag(k), (1u << 3) | 2u);
    pb::PutSessionArtifactRequest j;
    j.Job = "job";
    EXPECT_EQ(tag(j), (2u << 3) | 2u);
    pb::PutSessionArtifactRequest f;
    f.Files = gopp::append(std::move(f.Files), file("a.xml", "x"));
    EXPECT_EQ(tag(f), (3u << 3) | 2u);
    pb::GetSessionArtifactRequest g;
    g.Key = key('a');
    EXPECT_EQ(tag(g), (1u << 3) | 2u);
    pb::SessionArtifact sa;
    sa.Files = gopp::append(std::move(sa.Files), file("a.xml", "x"));
    EXPECT_EQ(tag(sa), (2u << 3) | 2u);
    EXPECT_EQ(pb::Cache_PutSessionArtifact_FullMethodName, "/jolt.cache.v1.Cache/PutSessionArtifact");
    EXPECT_EQ(pb::Cache_GetSessionArtifact_FullMethodName, "/jolt.cache.v1.Cache/GetSessionArtifact");
}

TEST_F(ContractCacheENGINE016, PartsOfOneKeyMergeSortedByPathAndAreKeptPerBuildTaskInstanceAndArtifact) {
    putNars({"<testsuites a/>", "<testsuites b/>"});
    Stubs worker(server->Addr(), server->Token(jolt::sec::Role::worker));
    ASSERT_FALSE(putSession(worker, key('a'), {file("z.xml", "<testsuites b/>")}));
    ASSERT_FALSE(putSession(worker, key('a'), {file("lib.tests.xml", "<testsuites a/>")}, "another job"));
    // Any role reads it, every part so far, sorted by path.
    Stubs dev(server->Addr(), server->Token(jolt::sec::Role::developer));
    auto [res, err] = getSession(dev, key('a'));
    ASSERT_FALSE(err) << err;
    ASSERT_EQ(res->Files.size(), 2u);
    EXPECT_EQ(std::string(res->Files[0]->Path.view()), "lib.tests.xml");
    EXPECT_EQ(str(res->Files[0]->Hash), raw32(HashBytes("<testsuites a/>")));
    EXPECT_EQ(res->Files[0]->Size_, std::string("<testsuites a/>").size());
    EXPECT_EQ(std::string(res->Files[1]->Path.view()), "z.xml");
    ASSERT_TRUE(res->Key);
    EXPECT_EQ(std::string(res->Key->Artifact.view()), "junit");
    // Another build, task instance or artifact: none was uploaded.
    EXPECT_EQ(codeOf(getSession(dev, key('b')).second), codes::NotFound);
    EXPECT_EQ(codeOf(getSession(dev, key('a', "other@linux-amd64-gcc")).second), codes::NotFound);
    EXPECT_EQ(codeOf(getSession(dev, key('a', "unittests@linux-amd64-gcc", "logs")).second), codes::NotFound);
}

TEST_F(ContractCacheENGINE016, APathTwoPartsGiveIsInvalidAndAMissingObjectAPrecondition) {
    putNars({"<testsuites a/>"});
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    ASSERT_FALSE(putSession(ci, key('a'), {file("lib.tests.xml", "<testsuites a/>")}));
    auto twice = putSession(ci, key('a'), {file("lib.tests.xml", "<testsuites a/>")});
    EXPECT_EQ(codeOf(twice), codes::InvalidArgument);
    EXPECT_NE(messageOf(twice).find("lib.tests.xml"), std::string::npos) << messageOf(twice);
    EXPECT_EQ(codeOf(putSession(ci, key('c'), {file("x.xml", "never uploaded")})), codes::FailedPrecondition);
    EXPECT_EQ(codeOf(getSession(ci, key('c')).second), codes::NotFound);
    // A key without a build id, task instance or name.
    auto noBuild = key('a');
    noBuild->BuildId = {};
    EXPECT_EQ(codeOf(putSession(ci, noBuild, {file("lib.tests.xml", "<testsuites a/>")})), codes::InvalidArgument);
    EXPECT_EQ(codeOf(putSession(ci, key('d', ""), {file("lib.tests.xml", "<testsuites a/>")})), codes::InvalidArgument);
    EXPECT_EQ(codeOf(putSession(ci, key('d', "unittests", ""), {file("lib.tests.xml", "<testsuites a/>")})), codes::InvalidArgument);
}

TEST_F(ContractCacheENGINE016, SecurityOnlyATokenThatMayWriteUploadsASessionArtifact) {
    putNars({"<testsuites a/>"});
    Stubs dev(server->Addr(), server->Token(jolt::sec::Role::developer));
    auto denied = putSession(dev, key('a'), {file("lib.tests.xml", "<testsuites a/>")});
    EXPECT_EQ(codeOf(denied), codes::PermissionDenied);
    EXPECT_EQ(codeOf(getSession(dev, key('a')).second), codes::NotFound);
    Stubs anon(server->Addr(), "");
    EXPECT_EQ(codeOf(putSession(anon, key('a'), {file("lib.tests.xml", "<testsuites a/>")})), codes::Unauthenticated);
    EXPECT_EQ(codeOf(getSession(anon, key('a')).second), codes::Unauthenticated);
}

TEST_F(ContractCacheENGINE016, S09_TheSharedCacheKeepsSessionArtifactsOnlyForTheirBuild) {
    putNars({"<testsuites a/>"});
    Stubs worker(server->Addr(), server->Token(jolt::sec::Role::worker));
    ASSERT_FALSE(putSession(worker, key('a'), {file("lib.tests.xml", "<testsuites a/>")}));
    ASSERT_FALSE(putSession(worker, key('b'), {file("lib.tests.xml", "<testsuites a/>")}));
    Stubs ci(server->Addr(), server->Token(jolt::sec::Role::ci));
    ASSERT_FALSE(getSession(ci, key('a')).second);
    // Releasing some holds of the build keeps them; releasing all drops them.
    pb::ReleaseHoldsRequest some;
    some.BuildId = build('a');
    some.Fingerprints = gopp::append(std::move(some.Fingerprints), raw(base(1)));
    ASSERT_FALSE(ci.cache->ReleaseHolds(ci.ctx(), some).second);
    ASSERT_FALSE(getSession(ci, key('a')).second);
    pb::ReleaseHoldsRequest all;
    all.BuildId = build('a');
    all.All = true;
    ASSERT_FALSE(ci.cache->ReleaseHolds(ci.ctx(), all).second);
    auto [gone, err] = getSession(ci, key('a'));
    EXPECT_EQ(codeOf(err), codes::NotFound);
    // Another build's are kept.
    EXPECT_FALSE(getSession(ci, key('b')).second);
}
