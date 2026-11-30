// contracts/scheduler.proto, as generated at build time by protoc and
// protoc-gen-gopp (ADR-0010): its services exist under the names of the
// contract, and its messages keep their fields through the wire format.
#include "dist/wire.hpp"
#include "ident/nix.hpp"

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

namespace {

template <class M>
M throughTheWire(const M& m) {
    auto [wire, err] = gopp::proto::Marshal(m);
    EXPECT_TRUE(err == nullptr);
    M back;
    EXPECT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    return back;
}

}  // namespace

TEST(ContractDIST005, TheNixEnvironmentSurvivesTheWireFormat) {
    // OpenBuild.nix_environment and Assign.nix_environment (DIST-005).
    pb::ClientEvent e;
    e.Open = gopp::make_ptr<pb::OpenBuild>();
    auto& n = e.Open->NixEnvironment = gopp::make_ptr<pb::NixEnvironment>();
    n->Identity = bytes(std::string(32, 'E'));
    auto v = gopp::make_ptr<pb::EnvVar>();
    v->Name = "PATH";
    v->Value = "/nix/store/9w3fk2-cmake-3.30.5/bin";
    n->Variables = gopp::append(std::move(n->Variables), v);
    auto p = gopp::make_ptr<pb::StorePath>();
    p->Name = "9w3fk2-cmake-3.30.5";
    p->NarSize = 4ULL << 30;
    n->Closure = gopp::append(std::move(n->Closure), p);
    n->Platform = gopp::make_ptr<pb::Platform>();
    n->Platform->Os = "linux";
    n->Platform->Arch = "amd64";
    auto back = throughTheWire(e);
    ASSERT_TRUE(back.Open && back.Open->NixEnvironment);
    const auto& b = *back.Open->NixEnvironment;
    EXPECT_EQ(str(b.Identity), std::string(32, 'E'));
    ASSERT_EQ(b.Variables.size(), 1u);
    EXPECT_EQ(std::string(b.Variables[0]->Name), "PATH");
    ASSERT_EQ(b.Closure.size(), 1u);
    EXPECT_EQ(std::string(b.Closure[0]->Name), "9w3fk2-cmake-3.30.5");
    EXPECT_EQ(b.Closure[0]->NarSize, 4ULL << 30);
    EXPECT_EQ(std::string(b.Platform->Arch), "amd64");
    // Without it, an open has none.
    pb::ClientEvent plain;
    plain.Open = gopp::make_ptr<pb::OpenBuild>();
    EXPECT_FALSE(throughTheWire(plain).Open->NixEnvironment);
}

TEST(ContractDIST005, S18_S20_LocalStorePathsTheirDeriversAndDerivationsSurviveTheWireFormat) {
    // StorePath.local = 3, StorePath.deriver = 4, NixEnvironment.derivations
    // = 5, NixDerivation.name = 1 and content = 2.
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::StorePath l;
    l.Local = true;
    EXPECT_EQ(tag(l), (3u << 3) | 0u);
    pb::StorePath d;
    d.Deriver = "4a8k2-joltpkgs-host-tools.drv";
    EXPECT_EQ(tag(d), (4u << 3) | 2u);
    pb::NixEnvironment e;
    e.Derivations = gopp::append(std::move(e.Derivations), gopp::make_ptr<pb::NixDerivation>());
    EXPECT_EQ(tag(e), (5u << 3) | 2u);
    pb::NixDerivation n;
    n.Name = "x.drv";
    EXPECT_EQ(tag(n), (1u << 3) | 2u);
    pb::NixDerivation c;
    c.Content = bytes("Derive(");
    EXPECT_EQ(tag(c), (2u << 3) | 2u);

    // The client's environment through the wire and back (dist::ToWire,
    // FromWire): local marks, derivers and derivations, sorted by name.
    jolt::ident::NixEnvironment env;
    env.closure = {{"9w3fk2-cmake-3.30.5", 10, false, ""},
                   {"abc123-joltpkgs-host-tools", 20, true, "4a8k2-joltpkgs-host-tools.drv"},
                   {"bcd234-uploaded", 30, true, ""}};
    env.derivations = {{"5b9l3-source.drv", "Derive(b)"}, {"4a8k2-joltpkgs-host-tools.drv", "Derive(a)"}};
    env.os = "linux";
    env.arch = "amd64";
    env.identity = jolt::ident::NixEnvironmentIdentity(env);
    auto back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(env)));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(back));
    const auto& b = std::get<jolt::ident::NixEnvironment>(back);
    EXPECT_EQ(b.closure, env.closure);
    ASSERT_EQ(b.derivations.size(), 2u);
    EXPECT_EQ(b.derivations[0], (jolt::ident::NixDerivation{"4a8k2-joltpkgs-host-tools.drv", "Derive(a)"}));
    EXPECT_EQ(b.derivations[1], (jolt::ident::NixDerivation{"5b9l3-source.drv", "Derive(b)"}));
    // Neither is part of the environment's identity.
    jolt::ident::NixEnvironment plain = env;
    for (auto& p : plain.closure) {
        p.local = false;
        p.deriver.clear();
    }
    plain.derivations.clear();
    EXPECT_EQ(jolt::ident::NixEnvironmentIdentity(plain), env.identity);
}

TEST(ContractDIST005, WorkersReportNixAndTheirStorePathsAndWhatTheyCouldntRealise) {
    pb::WorkerEvent r;
    r.Register = gopp::make_ptr<pb::RegisterWorker>();
    r.Register->HasNix = true;
    r.Register->StorePaths = gopp::append(gopp::slice<gopp::string>{}, gopp::string("9w3fk2-cmake-3.30.5"));
    auto rb = throughTheWire(r);
    EXPECT_TRUE(rb.Register->HasNix);
    ASSERT_EQ(rb.Register->StorePaths.size(), 1u);

    pb::WorkerEvent h;
    h.Heartbeat = gopp::make_ptr<pb::Heartbeat>();
    h.Heartbeat->StorePathsAdded = gopp::append(gopp::slice<gopp::string>{}, gopp::string("a"));
    h.Heartbeat->StorePathsRemoved = gopp::append(gopp::slice<gopp::string>{}, gopp::string("b"));
    auto hb = throughTheWire(h);
    EXPECT_EQ(std::string(hb.Heartbeat->StorePathsAdded[0]), "a");
    EXPECT_EQ(std::string(hb.Heartbeat->StorePathsRemoved[0]), "b");

    pb::WorkerEvent u;
    u.EnvironmentUnavailable = gopp::make_ptr<pb::EnvironmentUnavailable>();
    u.EnvironmentUnavailable->Environment = bytes(std::string(32, 'E'));
    u.EnvironmentUnavailable->StorePath = "9w3fk2-cmake-3.30.5";
    u.EnvironmentUnavailable->Error = "error: some substitutes failed";
    auto ub = throughTheWire(u);
    ASSERT_TRUE(ub.EnvironmentUnavailable);
    EXPECT_EQ(std::string(ub.EnvironmentUnavailable->StorePath), "9w3fk2-cmake-3.30.5");

    pb::WorkerEvent run;
    run.Running = gopp::make_ptr<pb::AttemptRunning>();
    run.Running->Realised = gopp::make_ptr<pb::FetchStats>();
    run.Running->Realised->Bytes = 1000;
    EXPECT_EQ(throughTheWire(run).Running->Realised->Bytes, 1000u);
}

TEST(ContractDIST005, AJobsIdentitiesInsideTheEnvironmentGoByStorePath) {
    pb::JobDescription d;
    d.NixEnvironment = bytes(std::string(32, 'E'));
    d.Influences = gopp::make_ptr<pb::JobInfluences>();
    auto h = gopp::make_ptr<pb::ResolvedIdentity>();
    h->Name = "cmake";
    h->StorePath = gopp::make_ptr<pb::StorePathFile>();
    h->StorePath->StorePath = "9w3fk2-cmake-3.30.5";
    h->StorePath->Path = "bin/cmake";
    d.Influences->Hosts = gopp::append(std::move(d.Influences->Hosts), h);
    auto back = throughTheWire(d);
    EXPECT_EQ(str(back.NixEnvironment), std::string(32, 'E'));
    ASSERT_EQ(back.Influences->Hosts.size(), 1u);
    ASSERT_TRUE(back.Influences->Hosts[0]->StorePath);
    EXPECT_FALSE(back.Influences->Hosts[0]->Digest);
    EXPECT_EQ(std::string(back.Influences->Hosts[0]->StorePath->Path), "bin/cmake");
}

TEST(ContractDIST005, S14_NixToolchainIsField11OfTheJobDescription) {
    // JobDescription.nix_toolchain = 11 (DIST-005).
    pb::JobDescription d;
    d.NixEnvironment = bytes(std::string(32, 'E'));
    d.NixToolchain = true;
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_NE(w.find(std::string("\x58\x01", 2)), std::string::npos) << "field 11, varint 1";
    EXPECT_TRUE(throughTheWire(d).NixToolchain);
    // Unset, the field isn't on the wire and reads as false.
    pb::JobDescription plain;
    plain.NixEnvironment = bytes(std::string(32, 'E'));
    EXPECT_FALSE(throughTheWire(plain).NixToolchain);
}

TEST(ContractSANDBOX004, CapsIsField20OfJobInfluences) {
    // JobInfluences.caps = 20, repeated string (SANDBOX-004).
    pb::JobInfluences j;
    j.Caps = gopp::append(std::move(j.Caps), gopp::string("network"));
    auto [wire, err] = gopp::proto::Marshal(j);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_NE(w.find(std::string("\xa2\x01\x07network", 10)), std::string::npos) << "field 20, length-delimited";
    pb::JobInfluences back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Caps.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(back.Caps[0])), "network");
    // Unset, the field is not on the wire at all.
    auto [empty, err2] = gopp::proto::Marshal(pb::JobInfluences{});
    ASSERT_TRUE(err2 == nullptr);
    EXPECT_EQ(empty.size(), 0u);
}

namespace {

// RegisterWorker.caps = 14, repeated string: a worker's offered
// capabilities by name (SANDBOX-005, SANDBOX-006, SANDBOX-007, DIST-002).
void expectRegisterWorkerCaps(const std::string& cap) {
    pb::RegisterWorker r;
    r.WorkerId = "w1";
    r.Caps = gopp::append(std::move(r.Caps), gopp::string(cap));
    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    std::string field = std::string("\x72", 1) + static_cast<char>(cap.size()) + cap;
    EXPECT_NE(w.find(field), std::string::npos) << "field 14, length-delimited";
    pb::RegisterWorker back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Caps.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(back.Caps[0])), cap);
}

}  // namespace

TEST(ContractSANDBOX005, AWorkerOffersKvmInField14OfRegisterWorker) { expectRegisterWorkerCaps("kvm"); }

TEST(ContractSANDBOX006, AWorkerOffersADeviceByNameInRegisterWorkerCaps) { expectRegisterWorkerCaps("device.board1"); }

TEST(ContractSANDBOX007, AWorkerOffersASecretByNameInRegisterWorkerCaps) {
    expectRegisterWorkerCaps("secret.signing_key");
    // A job's description carries the capability's name, never a value.
    pb::JobInfluences j;
    j.Caps = gopp::append(std::move(j.Caps), gopp::string("secret.signing_key"));
    auto [wire, err] = gopp::proto::Marshal(j);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_EQ(w, std::string("\xa2\x01\x12secret.signing_key", 21));
}
