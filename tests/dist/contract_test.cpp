// contracts/scheduler.proto, as generated at build time by protoc and
// protoc-gen-gopp (ADR-0010): its services exist under the names of the
// contract, and its messages keep their fields through the wire format.
#include "scheduler.pb.hpp"
#include "scheduler_grpc.pb.hpp"

#include <gopp/proto.hpp>

#include <gtest/gtest.h>

namespace pb = jolt::scheduler::v1;

namespace {

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}

std::string str(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

}  // namespace

TEST(ContractDIST001, TheSchedulerServicesHaveTheContractsNames) {
    EXPECT_EQ(pb::Builds_Build_FullMethodName, "/jolt.scheduler.v1.Builds/Build");
    EXPECT_EQ(pb::Workers_Work_FullMethodName, "/jolt.scheduler.v1.Workers/Work");
    EXPECT_EQ(std::string(pb::Builds_ServiceDesc.ServiceName), "jolt.scheduler.v1.Builds");
    EXPECT_EQ(std::string(pb::Workers_ServiceDesc.ServiceName), "jolt.scheduler.v1.Workers");
    // Both are bidirectional streams.
    ASSERT_EQ(pb::Builds_ServiceDesc.Streams.size(), 1u);
    EXPECT_TRUE(pb::Builds_ServiceDesc.Streams[0].ServerStreams);
    EXPECT_TRUE(pb::Builds_ServiceDesc.Streams[0].ClientStreams);
    ASSERT_EQ(pb::Workers_ServiceDesc.Streams.size(), 1u);
    EXPECT_TRUE(pb::Workers_ServiceDesc.Streams[0].ServerStreams);
    EXPECT_TRUE(pb::Workers_ServiceDesc.Streams[0].ClientStreams);
}

TEST(ContractDIST001, AJobDescriptionSurvivesTheWireFormat) {
    pb::JobDescription d;
    d.Name = "lib cxx.compile lib/a.o";
    d.TaskInstance = "lib";
    d.Configuration = "linux-amd64-gcc";
    d.Platform = gopp::make_ptr<pb::Platform>();
    d.Platform->Os = "linux";
    d.Platform->Arch = "amd64";
    d.Fingerprint = bytes(std::string(32, '\x7f'));
    d.IsCompile = true;
    d.Influences = gopp::make_ptr<pb::JobInfluences>();
    d.Influences->FormatVersion = 1;
    d.Influences->Kind = "cxx.compile";
    auto in = gopp::make_ptr<pb::FileId>();
    in->Path = "lib/a.cpp";
    in->Content = bytes(std::string(32, '\x01'));
    in->LinkTarget = gopp::string("b.cpp");
    d.Influences->Inputs = gopp::append(std::move(d.Influences->Inputs), in);
    d.Execution = gopp::make_ptr<pb::JobExecution>();
    auto dep = gopp::make_ptr<pb::DependencyArtifact>();
    dep->StagedAt = "linux-amd64-gcc/net/headers";
    dep->JobId = 0;  // set, though zero: optional keeps presence
    d.Execution->Dependencies = gopp::append(std::move(d.Execution->Dependencies), dep);
    d.Execution->Resources = gopp::make_ptr<pb::Resources>();
    d.Execution->Resources->Memory = 64ULL << 30;

    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    pb::JobDescription back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    EXPECT_EQ(std::string(back.Name), "lib cxx.compile lib/a.o");
    EXPECT_EQ(std::string(back.Platform->Os), "linux");
    EXPECT_EQ(str(back.Fingerprint), std::string(32, '\x7f'));
    EXPECT_TRUE(back.IsCompile);
    ASSERT_EQ(back.Influences->Inputs.size(), 1u);
    EXPECT_EQ(std::string(back.Influences->Inputs[0]->Path), "lib/a.cpp");
    ASSERT_TRUE(back.Influences->Inputs[0]->LinkTarget.has_value());
    EXPECT_EQ(std::string(*back.Influences->Inputs[0]->LinkTarget), "b.cpp");
    ASSERT_EQ(back.Execution->Dependencies.size(), 1u);
    ASSERT_TRUE(back.Execution->Dependencies[0]->JobId.has_value());
    EXPECT_EQ(*back.Execution->Dependencies[0]->JobId, 0u);
    ASSERT_TRUE(back.Execution->Resources->Memory.has_value());
    EXPECT_EQ(*back.Execution->Resources->Memory, 64ULL << 30);
}

TEST(ContractDIST001, OpenBuildCarriesTheClientsVersions) {
    // DIST-001-S18: the open names the client's fingerprint format version
    // and Jolt version, so that the scheduler can refuse it naming both.
    pb::ClientEvent e;
    e.Seq = 1;
    e.Open = gopp::make_ptr<pb::OpenBuild>();
    e.Open->FingerprintFormatVersion = 1;
    e.Open->JoltVersion = "0.1.0";
    e.Open->Priority = -3;
    auto [wire, err] = gopp::proto::Marshal(e);
    ASSERT_TRUE(err == nullptr);
    pb::ClientEvent back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_TRUE(back.Open);
    EXPECT_EQ(back.Open->FingerprintFormatVersion, 1u);
    EXPECT_EQ(std::string(back.Open->JoltVersion), "0.1.0");
    EXPECT_EQ(back.Open->Priority, -3);
}
