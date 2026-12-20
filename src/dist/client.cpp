#include "dist/client.hpp"

#include "dist/wire.hpp"

#include "sec/client.hpp"
#include "sec/grpc.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/io.hpp>
#include <gopp/proto.hpp>
#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <atomic>
#include <cstring>
#include <format>

namespace jolt::dist {

namespace {

using gopp::make_ptr;
using gopp::ptr;
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace context = gopp::context;

using Stream = grpc::BidiStreamingClient<pb::ClientEvent, pb::BuildEvent>;

// The largest message the scheduler accepts (DIST-004).
constexpr int MaxMessageSize = static_cast<int>(MaxMessageBytes);
// A ClientEvent's seq and the tag and length of its SubmitJobs, at most.
constexpr std::size_t SubmitEnvelope = 11 + 6;

// What an OpenBuild has besides its Nix environment and toolchains, at
// most: seq, the open's tag and length, the build id, the versions and
// the other fields.
constexpr std::size_t NixOpenEnvelope = 64 * 1024;

// The bytes a job adds to a SubmitJobs.
std::size_t submittedSize(const pb::ClusterJob& j) { return FieldSize(static_cast<std::size_t>(gopp::proto::Size(j))); }

gopp::slice<gopp::byte> bytes(std::string_view s) {
    auto out = gopp::slice<gopp::byte>::make(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
std::string str(const gopp::string& s) { return std::string(std::string_view(s)); }

struct Failure {
    codes::Code code = codes::OK;
    std::string message;
    bool ok() const { return code == codes::OK; }
};

Failure failureOf(const gopp::error& err) {
    if (!err) return {};
    if (err == gopp::io::EOF_) return Failure{codes::Unavailable, "the scheduler closed the stream"};
    auto s = grpc::status::Convert(err);
    return Failure{s->Code(), std::string(s->Message().view())};
}

// Whether another attempt may reach the scheduler (principles.md,
// Resilience): no connection, no answer in time, or a server stopping.
bool retryable(codes::Code c) {
    return c == codes::Unavailable || c == codes::DeadlineExceeded || c == codes::Canceled || c == codes::Internal || c == codes::Unknown;
}

}  // namespace

// "https://host[:port][/]" to "host:port".
std::variant<std::string, std::string> SchedulerTarget(const std::string& url) {
    constexpr std::string_view scheme = "https://";
    using R = std::variant<std::string, std::string>;
    if (!url.starts_with(scheme)) return R(std::in_place_index<1>, std::format("{}: the url isn't https", url));
    std::string rest = url.substr(scheme.size());
    while (rest.ends_with("/")) rest.pop_back();
    if (rest.empty() || rest.find('/') != std::string::npos) return R(std::in_place_index<1>, std::format("{}: the url must be https://<host>[:<port>]", url));
    bool hasPort = rest.starts_with("[") ? rest.find("]:") != std::string::npos : rest.find(':') != std::string::npos;
    if (!hasPort) rest += ":443";
    return R(std::in_place_index<0>, rest);
}

namespace {

std::string platformText(const RemoteToolchainRequest& t) { return t.os + "/" + t.arch; }

}  // namespace

struct RemoteBuild::State : std::enable_shared_from_this<State> {
    RemoteOptions o;
    std::string target;
    gopp::tls::Config tls;

    // Held while a message is sent and while a connection is made, so that
    // messages go out in the order of their seq.
    gopp::sync::Mutex sendMu;
    gopp::sync::Mutex mu;
    gopp::sync::Cond cond{&mu};

    ptr<grpc::ClientConn> cc;
    ptr<Stream> stream;  // none while disconnected
    context::CancelFunc cancel;
    std::uint64_t seq = 0;        // of the last ClientEvent sent
    std::uint64_t lastEvent = 0;  // of the last BuildEvent received
    std::uint64_t acked = 0;
    // What was sent since the build was opened, for an attach to send again
    // what the scheduler didn't receive (BuildAttached.last_client_seq).
    std::vector<pb::ClientEvent> sent;

    struct Choice {
        std::string identity;
        std::string triple;  // ToolchainChoice.triple (DIST-001)
        std::string clang_tidy;  // ToolchainChoice.clang_tidy (CXX-010 rule 12)
        bool unavailable = false;
    };
    std::vector<Choice> choices;

    struct Job {
        ptr<pb::JobDescription> description;
        bool inputs_ready = false;
        bool final = false;
        RemoteResult result;
        std::uint32_t attempt = 0;
        std::vector<sandbox::OutputPart> output;  // of the current attempt, each part on its stream
        std::string workspace_dir;
        std::function<void()> running;
        RemoteBuild::OutputFn output_fn;
        bool ran = false;
        // ENGINE-006 rule 14: told when its attempt's command succeeded
        // (JobCommandSucceeded), and when a later attempt undid that.
        std::function<void(bool)> command_succeeded;
        bool command_done = false;
        // DIST-001: the attempt the scheduler assigned to the client, while
        // the client hasn't reported it; pending until Wait hands it out.
        std::uint32_t client_attempt = 0;
        bool on_client = false;
        bool client_pending = false;
        bool client_only = false;  // it reads an artifact only the local cache holds
    };
    std::map<std::uint64_t, Job> jobs;
    std::uint64_t nextJob = 1;
    bool opened = false;       // the build was opened once: another open resubmits it
    std::chrono::steady_clock::time_point openedAt{};  // when it was first opened
    bool resubmitted = false;  // it was resubmitted (DIST-004)
    std::uint64_t connections = 0;

    // The build's Nix environment as OpenBuild sends it, and the batches of
    // derivations and input sources sent after it when they don't fit in it
    // (ClientEvent.nix_derivations, DIST-005).
    ptr<pb::NixEnvironment> nixOpen;
    std::vector<pb::NixDerivations> nixBatches;

    std::optional<std::string> fatal;  // the scheduler is lost for good
    bool finishing = false;
    bool readerDone = true;

    void debug(const std::string& line) {
        if (o.debug) o.debug(line);
    }

    // ---- connections

    void closeStream() {
        if (cancel) cancel();
        cancel = nullptr;
        stream = nullptr;
        if (cc) cc->Close();
        cc = nullptr;
    }

    // One attempt to open (or resubmit) the build, or to attach to it,
    // under sendMu. On success the stream is installed and its reader runs.
    Failure connect(bool open) {
        {
            std::lock_guard g(mu);
            closeStream();
        }
        auto [conn, derr] = grpc::NewClient(target, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(tls)),
                                                     grpc::WithPerRPCCredentials(sec::BearerCredentials(o.token)),
                                                     grpc::WithDefaultCallOptions_MaxCallRecvMsgSize(MaxMessageSize)});
        if (derr) return failureOf(derr);
        auto [ctx, cancelCtx] = context::WithCancel(context::Background());
        auto fail = [&](Failure f) {
            cancelCtx();
            conn->Close();
            return f;
        };
        auto [s, serr] = pb::NewBuildsClient(conn)->Build(ctx);
        if (serr) return fail(failureOf(serr));
        // No answer within the timeout: the attempt fails.
        auto answered = std::make_shared<std::atomic<bool>>(false);
        auto timedOut = std::make_shared<std::atomic<bool>>(false);
        {
            auto c = cancelCtx;
            auto limit = o.answer_timeout;
            gopp::go([answered, timedOut, c, limit] {
                auto until = std::chrono::steady_clock::now() + limit;
                while (!answered->load() && std::chrono::steady_clock::now() < until) gopp::time::Sleep(gopp::time::Millisecond * 20);
                if (!answered->load()) {
                    timedOut->store(true);
                    c();
                }
            });
        }
        pb::ClientEvent first;
        std::uint64_t firstSeq;
        {
            std::lock_guard g(mu);
            firstSeq = ++seq;
        }
        first.Seq = firstSeq;
        if (open) {
            auto& op = first.Open = make_ptr<pb::OpenBuild>();
            op->Priority = o.priority;
            op->KeepGoing = o.keep_going;
            op->FingerprintFormatVersion = o.fingerprint_format_version;
            op->BuildId = bytes(std::string_view(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size()));
            op->JoltVersion = gopp::string(o.jolt_version);
            for (const auto& t : o.toolchains) {
                auto r = make_ptr<pb::ToolchainRequest>();
                r->Configuration = gopp::string(t.configuration);
                r->Platform = make_ptr<pb::Platform>();
                r->Platform->Os = gopp::string(t.os);
                r->Platform->Arch = gopp::string(t.arch);
                r->Kind = gopp::string(t.kind);
                r->Version = gopp::string(t.version);
                r->TargetArch = gopp::string(t.target_arch);  // DIST-001 rule 10
                op->Toolchains = gopp::append(std::move(op->Toolchains), r);
            }
            // The build's Nix environment, again with a resubmit (DIST-005).
            op->NixEnvironment = nixOpen;
        } else {
            auto& at = first.Attach = make_ptr<pb::AttachBuild>();
            at->BuildId = bytes(std::string_view(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size()));
            std::lock_guard g(mu);
            at->LastEventSeq = lastEvent;
        }
        if (auto err = s->Send(first)) {
            answered->store(true);
            auto [m, rerr] = s->Recv();  // the status that ended the call
            return fail(failureOf(rerr ? rerr : err));
        }
        auto [answer, rerr] = s->Recv();
        answered->store(true);
        if (rerr) {
            if (timedOut->load()) return fail(Failure{codes::DeadlineExceeded, std::format("no answer within {} ms", o.answer_timeout.count())});
            return fail(failureOf(rerr));
        }
        std::vector<pb::ClientEvent> resend;
        {
            std::lock_guard g(mu);
            if (open) {
                if (!answer->Opened) return fail(Failure{codes::Internal, "the scheduler didn't answer the open with opened"});
                takeChoices(*answer->Opened);
                // A resubmit (DIST-004): every job that isn't final, with
                // its job id and without deps (cluster jobs never have deps
                // here: a job is submitted once what it reads is final).
                sent.clear();
                lastEvent = 0;
                acked = 0;
                // The derivations and input sources that didn't fit in the
                // open, before any job (DIST-005).
                for (const auto& batch : nixBatches) {
                    pb::ClientEvent e;
                    e.Seq = ++seq;
                    e.NixDerivations = make_ptr<pb::NixDerivations>(batch);
                    sent.push_back(e);
                    resend.push_back(e);
                }
                // In messages of at most 16 MiB (DIST-004); every job
                // fits alone, or Submit failed it.
                std::vector<ptr<pb::ClusterJob>> batch;
                std::size_t batchSize = SubmitEnvelope;
                auto flush = [&] {
                    if (batch.empty()) return;
                    pb::ClientEvent e;
                    e.Seq = ++seq;
                    e.Jobs = make_ptr<pb::SubmitJobs>();
                    for (auto& j : batch) e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), j);
                    batch.clear();
                    batchSize = SubmitEnvelope;
                    sent.push_back(e);
                    resend.push_back(e);
                };
                if (opened) resubmitted = true;
                else openedAt = std::chrono::steady_clock::now();
                opened = true;
                for (auto& [id, j] : jobs) {
                    if (j.final) continue;
                    auto cj = make_ptr<pb::ClusterJob>();
                    cj->JobId = id;
                    cj->InputsReady = j.inputs_ready;
                    cj->Description = j.description;
                    // Still on the client, and what reads only the client's
                    // artifacts (DIST-001 rules 31 and 33).
                    if (j.on_client) {
                        cj->OnClient = true;
                        cj->ClientAttempt = j.client_attempt;
                    }
                    cj->ClientOnly = j.client_only;
                    std::size_t n = submittedSize(*cj);
                    if (batchSize + n > MaxMessageBytes) flush();
                    batch.push_back(cj);
                    batchSize += n;
                }
                flush();
                cond.Broadcast();
            } else {
                if (!answer->Attached) return fail(Failure{codes::Internal, "the scheduler didn't answer the attach with attached"});
                std::uint64_t got = answer->Attached->LastClientSeq;
                for (const auto& e : sent) {
                    if (e.Seq > got) resend.push_back(e);
                }
                if (!opened) {
                    // The first open reached the scheduler but its answer
                    // didn't reach the client, whose retry was told the
                    // build is already open: this attach takes its place.
                    // The opened event comes in the replay, with the
                    // toolchain choices; what follows an open, the Nix
                    // batches, goes now (DIST-005).
                    choices.assign(o.toolchains.size(), Choice{});
                    for (const auto& batch : nixBatches) {
                        pb::ClientEvent e;
                        e.Seq = ++seq;
                        e.NixDerivations = make_ptr<pb::NixDerivations>(batch);
                        sent.push_back(e);
                        resend.push_back(e);
                    }
                    openedAt = std::chrono::steady_clock::now();
                    opened = true;
                }
            }
        }
        for (const auto& e : resend) {
            if (auto err = s->Send(e)) return fail(failureOf(err));
        }
        {
            std::lock_guard g(mu);
            cc = conn;
            stream = s;
            cancel = cancelCtx;
            readerDone = false;
            ++connections;
        }
        auto self = shared_from_this();
        gopp::go([self, s] { self->read(s); });
        return {};
    }

    // The scheduler's toolchain choices of the open, under mu.
    void takeChoices(const pb::BuildOpened& ev) {
        choices.assign(o.toolchains.size(), Choice{});
        const auto& ts = ev.Toolchains;
        for (std::size_t i = 0; i < ts.size() && i < choices.size(); ++i) {
            if (!ts[i]) continue;
            choices[i].identity = text(ts[i]->Identity);
            choices[i].triple = str(ts[i]->Triple);
            choices[i].clang_tidy = text(ts[i]->ClangTidy);
            choices[i].unavailable = ts[i]->Unavailable;
        }
        cond.Broadcast();
    }

    // Reaches the scheduler again after the stream ended (principles.md,
    // Resilience): attaches to the build, or resubmits it if the scheduler
    // no longer knows it, with the waits of backoff between failed
    // attempts. Whether it reconnected; if not, the build has lost it.
    bool reconnect(Failure why) {
        std::size_t attempt = 0;
        bool open = false;
        for (;;) {
            {
                std::lock_guard g(mu);
                if (finishing) return false;
            }
            Failure f;
            {
                std::lock_guard send(sendMu);
                f = connect(open);
            }
            if (f.ok()) {
                debug(std::format("{} the build on the scheduler {}", open ? "resubmitted" : "attached again to", o.url));
                return true;
            }
            if (!open && f.code == codes::NotFound) {
                // It restarted or dropped the build: resubmit (DIST-004).
                debug(std::format("the scheduler {} no longer knows the build: resubmitting it", o.url));
                open = true;
                continue;
            }
            if (open && f.code == codes::AlreadyExists) {
                open = false;
                continue;
            }
            if (!retryable(f.code)) {
                lose(std::format("the scheduler {} refused the build: {}", o.url, f.message));
                return false;
            }
            why = f;
            if (attempt >= o.backoff.size()) {
                lose(std::format("the scheduler {} is unreachable: {}", o.url, why.message));
                return false;
            }
            debug(std::format("the scheduler {} is unreachable ({}): trying again in {} ms", o.url, why.message, o.backoff[attempt].count()));
            gopp::time::Sleep(gopp::time::Duration(o.backoff[attempt]));
            ++attempt;
        }
    }

    // The build can't reach the scheduler any more: every job that isn't
    // final fails with why.
    void lose(const std::string& why) {
        std::lock_guard g(mu);
        fatal = why;
        for (auto& [id, j] : jobs) {
            if (j.final) continue;
            j.final = true;
            j.result.state = pb::JobState::FAILED;
            j.result.error = std::format("{}: {}", str(j.description->Name), why);
        }
        cond.Broadcast();
    }

    // ---- what the scheduler sends

    void read(ptr<Stream> s) {
        for (;;) {
            auto [e, err] = s->Recv();
            if (err) {
                Failure f = failureOf(err);
                bool done;
                {
                    std::lock_guard g(mu);
                    done = finishing || stream != s;
                    if (stream == s) stream = nullptr;
                }
                if (!done && f.code == codes::FailedPrecondition) {
                    // Another call of the same token attached to the build
                    // (DIST-004): this one doesn't retry.
                    lose(std::format("the scheduler {} ended the build's call: {}", o.url, f.message));
                    done = true;
                }
                if (!done) {
                    debug(std::format("the connection to the scheduler {} dropped: {}", o.url, f.message));
                    if (reconnect(f)) return;  // a new reader runs
                }
                std::lock_guard g(mu);
                if (stream == nullptr || stream == s) readerDone = true;
                cond.Broadcast();
                return;
            }
            handle(*e);
        }
    }

    void handle(const pb::BuildEvent& e) {
        bool ack = false;
        std::uint64_t ackSeq = 0;
        {
            std::lock_guard g(mu);
            if (e.Seq != 0) {
                if (e.Seq <= lastEvent) return;  // replayed, already handled
                lastEvent = e.Seq;
            }
            if (e.Opened) {
                // Replayed to an attach that took the place of the first
                // open (connect), or to one before any other event: the
                // choices of the open, which later events change.
                takeChoices(*e.Opened);
            } else if (e.Toolchain) {
                std::size_t i = e.Toolchain->RequestIndex;
                if (i < choices.size()) {
                    choices[i].identity = text(e.Toolchain->Identity);
                    choices[i].triple = str(e.Toolchain->Triple);
                    choices[i].clang_tidy = text(e.Toolchain->ClangTidy);
                    choices[i].unavailable = e.Toolchain->Unavailable;
                }
            } else if (e.JobState) {
                auto it = jobs.find(e.JobState->JobId);
                if (it != jobs.end() && !it->second.final) {
                    Job& j = it->second;
                    if (e.JobState->Attempt != j.attempt) {
                        // A new attempt: the output of one that didn't
                        // finish is dropped (contracts/scheduler.proto JobOutput).
                        j.attempt = e.JobState->Attempt;
                        j.output.clear();
                    }
                    if (j.command_done && e.JobState->State == pb::JobState::READY) {
                        // Returned to ready after its command succeeded:
                        // no more succeeded (ENGINE-006 rule 14).
                        j.command_done = false;
                        if (j.command_succeeded) {
                            auto f = j.command_succeeded;
                            mu.unlock();
                            f(false);
                            mu.lock();
                        }
                    }
                    if (e.JobState->State == pb::JobState::READY && !std::string_view(e.JobState->Cause).empty()) {
                        j.output.clear();
                        debug(std::format("{} returned to ready: {}", str(j.description->Name), str(e.JobState->Cause)));
                    }
                    if (e.JobState->State == pb::JobState::RUNNING) {
                        if (e.JobState->Command) j.workspace_dir = str(e.JobState->Command->WorkspaceDir);
                        if (!j.ran && j.running) {
                            j.ran = true;
                            auto f = j.running;
                            mu.unlock();
                            f();
                            mu.lock();
                        }
                    }
                }
            } else if (e.ClientAssign) {
                // Jobs the client runs itself (DIST-001): Wait hands them out.
                for (std::size_t k = 0; k < e.ClientAssign->Attempts.size(); ++k) {
                    const auto& a = e.ClientAssign->Attempts[k];
                    if (!a) continue;
                    auto it = jobs.find(a->JobId);
                    if (it == jobs.end() || it->second.final) continue;
                    it->second.client_attempt = a->Attempt;
                    it->second.on_client = true;
                    it->second.client_pending = true;
                }
            } else if (e.JobCommandSucceeded) {
                // Counted as succeeded from now on (ENGINE-006 rule 14).
                auto it = jobs.find(e.JobCommandSucceeded->JobId);
                if (it != jobs.end() && !it->second.final && e.JobCommandSucceeded->Attempt == it->second.attempt && !it->second.command_done) {
                    it->second.command_done = true;
                    if (it->second.command_succeeded) {
                        auto f = it->second.command_succeeded;
                        mu.unlock();
                        f(true);
                        mu.lock();
                    }
                }
            } else if (e.JobOutput) {
                auto it = jobs.find(e.JobOutput->JobId);
                if (it != jobs.end() && !it->second.final && e.JobOutput->Attempt == it->second.attempt) {
                    // On the stream the command wrote it to; stdout from a
                    // worker that doesn't say (contracts/scheduler.proto).
                    const std::string data = text(e.JobOutput->Data);
                    sandbox::AppendOutput(it->second.output, data, e.JobOutput->Stderr);
                    if (it->second.output_fn) {
                        auto f = it->second.output_fn;
                        const std::string dir = it->second.workspace_dir;
                        const bool err = e.JobOutput->Stderr;
                        mu.unlock();
                        f(data, err, dir);
                        mu.lock();
                    }
                }
            } else if (e.JobFinished) {
                auto it = jobs.find(e.JobFinished->JobId);
                if (it != jobs.end() && !it->second.final) {
                    Job& j = it->second;
                    const auto& f = *e.JobFinished;
                    j.final = true;
                    j.result.state = f.State;
                    j.result.worker = str(f.WorkerId);
                    std::string fp = text(f.Fingerprint);
                    if (fp.size() == j.result.fingerprint.size()) std::memcpy(j.result.fingerprint.data(), fp.data(), fp.size());
                    j.result.error = str(f.Error);
                    for (std::size_t k = 0; k < f.Mismatch.size(); ++k) {
                        if (!f.Mismatch[k]) continue;
                        j.result.mismatch.push_back({str(f.Mismatch[k]->Name), str(f.Mismatch[k]->Client), str(f.Mismatch[k]->Worker)});
                    }
                    j.result.output = j.output;
                    j.result.workspace_dir = j.workspace_dir;
                    j.result.run_ms = f.RunMs;
                    j.result.staging_ms = f.StagingMs;
                    j.result.detail = str(f.Detail);
                }
                ack = true;
            }
            cond.Broadcast();
            if (lastEvent >= acked + 64) ack = true;
            if (ack && lastEvent > acked) {
                acked = lastEvent;
                ackSeq = lastEvent;
            } else {
                ack = false;
            }
        }
        if (ack) {
            pb::ClientEvent a;
            a.Ack = make_ptr<pb::Ack>();
            a.Ack->Seq = ackSeq;
            send(std::move(a), false);
        }
    }

    // Sends a message on the current stream, if any; one that is kept is
    // sent again on an attach if the scheduler didn't receive it. A failed
    // send is noticed by the reader, which reconnects.
    void send(pb::ClientEvent e, bool keep) {
        std::lock_guard sending(sendMu);
        ptr<Stream> s;
        {
            std::lock_guard g(mu);
            e.Seq = ++seq;
            if (keep) sent.push_back(e);
            s = stream;
        }
        if (s) s->Send(e);
    }
};

std::variant<std::unique_ptr<RemoteBuild>, std::string> RemoteBuild::Open(RemoteOptions options) {
    auto s = std::make_shared<State>();
    s->o = std::move(options);
    auto target = SchedulerTarget(s->o.url);
    if (target.index() == 1) return std::get<1>(target);
    s->target = std::get<0>(target);
    auto tlsConfig = sec::ClientTLS(s->o.ca_pem);
    if (auto* e = std::get_if<std::string>(&tlsConfig)) return std::format("the ca: {}", *e);
    s->tls = std::get<gopp::tls::Config>(tlsConfig);
    // The Nix environment in OpenBuild when it fits there below the limit,
    // with room for the open's other fields; otherwise without its
    // derivations and input sources, which follow in batches (DIST-005).
    if (s->o.nix_environment) {
        auto env = make_ptr<pb::NixEnvironment>(ToWire(*s->o.nix_environment));
        pb::OpenBuild probe;
        probe.NixEnvironment = env;
        std::size_t others = 0;
        for (const auto& t : s->o.toolchains) others += FieldSize(t.configuration.size() + t.os.size() + t.arch.size() + t.kind.size() + t.version.size() +
                                                                    t.target_arch.size() + 40);
        if (NixOpenEnvelope + others + static_cast<std::size_t>(gopp::proto::Size(probe)) <= MaxMessageBytes) {
            s->nixOpen = env;
        } else {
            auto batches = SplitNixDerivations(*env, NixBatchLimit);
            if (auto* e = std::get_if<std::string>(&batches)) return std::format("the build's Nix environment can't be sent: {}", *e);
            s->nixBatches = std::get<std::vector<pb::NixDerivations>>(std::move(batches));
            s->nixOpen = WithoutNixDerivations(*env);
            s->debug(std::format("the build's Nix environment doesn't fit in the open: its {} derivations and {} input sources follow it in {} "
                                 "batches",
                                 env->Derivations.size(), env->Sources.size(), s->nixBatches.size()));
        }
    }

    std::lock_guard send(s->sendMu);
    std::size_t attempt = 0;
    bool open = true;
    for (;;) {
        Failure f = s->connect(open);
        if (f.ok()) break;
        const std::string& u = s->o.url;
        // An open that timed out may have reached the scheduler: its retry
        // is told the build is already open and attaches to it instead
        // (contracts/scheduler.proto, Builds.Build); a build dropped
        // meanwhile is opened again.
        if (open && f.code == codes::AlreadyExists) {
            s->debug(std::format("the scheduler {} already has the build open: attaching to it", u));
            open = false;
            continue;
        }
        if (!open && f.code == codes::NotFound) {
            open = true;
            continue;
        }
        switch (f.code) {
        case codes::Unauthenticated: return std::format("the scheduler {} refused the token: {}", u, f.message);
        case codes::PermissionDenied:
        case codes::InvalidArgument:
        case codes::FailedPrecondition: return std::format("the scheduler {} refused the build: {}", u, f.message);
        case codes::Unimplemented:
            return std::format("the scheduler {} doesn't speak the scheduler protocol of this client, Jolt {}: {}", u, s->o.jolt_version, f.message);
        default: break;
        }
        if (!retryable(f.code)) return std::format("the scheduler {} refused the build: {}", u, f.message);
        if (attempt >= s->o.backoff.size()) return std::format("the scheduler {} is unreachable: {}", u, f.message);
        s->debug(std::format("the scheduler {} is unreachable ({}): trying again in {} ms", u, f.message, s->o.backoff[attempt].count()));
        gopp::time::Sleep(gopp::time::Duration(s->o.backoff[attempt]));
        ++attempt;
    }
    return std::unique_ptr<RemoteBuild>(new RemoteBuild(s));
}

RemoteBuild::~RemoteBuild() {
    Finish();
    std::lock_guard g(s_->mu);
    s_->closeStream();
}

std::variant<RemoteToolchainChoice, std::string> RemoteBuild::Toolchain(std::size_t i) {
    std::lock_guard g(s_->mu);
    if (i >= s_->o.toolchains.size()) return std::string("no such toolchain request");
    const RemoteToolchainRequest& t = s_->o.toolchains[i];
    for (;;) {
        if (i < s_->choices.size()) {
            const auto& c = s_->choices[i];
            if (c.identity.size() == ident::Digest{}.size()) {
                RemoteToolchainChoice r;
                std::memcpy(r.identity.data(), c.identity.data(), r.identity.size());
                r.triple = c.triple;
                return r;
            }
            if (c.unavailable) {
                return std::format("no registered worker of {} reports a {} toolchain{} for the configuration \"{}\"", platformText(t), t.kind,
                                   t.version.empty() ? std::string() : std::format(" of version {}", t.version), t.configuration);
            }
        }
        if (s_->fatal) return *s_->fatal;
        s_->cond.Wait();
    }
}

std::variant<ident::Digest, std::string> RemoteBuild::ClangTidy(std::size_t i) {
    auto chosen = Toolchain(i);
    if (auto* e = std::get_if<std::string>(&chosen)) return *e;
    const ident::Digest toolchain = std::get<RemoteToolchainChoice>(chosen).identity;
    std::lock_guard g(s_->mu);
    const RemoteToolchainRequest& t = s_->o.toolchains[i];
    // Woken when the wait is over, as by any event.
    std::weak_ptr<State> weak = s_;
    auto deadline = s_->openedAt + s_->o.clang_tidy_wait;
    auto left = deadline - std::chrono::steady_clock::now();
    auto timer = gopp::time::AfterFunc(gopp::time::Duration(std::max<std::chrono::steady_clock::duration>(left, std::chrono::steady_clock::duration::zero())),
                                       [weak] {
                                           if (auto s = weak.lock()) {
                                               std::lock_guard g(s->mu);
                                               s->cond.Broadcast();
                                           }
                                       });
    std::variant<ident::Digest, std::string> out;
    for (;;) {
        const auto& c = s_->choices[i];
        if (c.clang_tidy.size() == ident::Digest{}.size()) {
            ident::Digest d;
            std::memcpy(d.data(), c.clang_tidy.data(), d.size());
            out = d;
            break;
        }
        if (s_->fatal) {
            out = *s_->fatal;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            out = std::format("no registered worker of {} that reports the {} toolchain identity {} for the configuration \"{}\" reports a clang-tidy "
                              "within {} s",
                              platformText(t), t.kind, ident::Hex(toolchain), t.configuration,
                              std::chrono::duration_cast<std::chrono::seconds>(s_->o.clang_tidy_wait).count());
            break;
        }
        s_->cond.Wait();
    }
    timer->Stop();
    return out;
}

std::uint64_t RemoteBuild::Submit(ptr<pb::JobDescription> description, bool inputs_ready, std::function<void()> running, bool client_only,
                                  OutputFn output, std::function<void(bool)> command_succeeded) {
    std::uint64_t id;
    pb::ClientEvent e;
    auto cj = make_ptr<pb::ClusterJob>();
    cj->InputsReady = inputs_ready;
    cj->Description = description;
    {
        std::lock_guard g(s_->mu);
        id = s_->nextJob++;
        cj->JobId = id;
        auto& j = s_->jobs[id];
        j.description = description;
        j.inputs_ready = inputs_ready;
        j.running = std::move(running);
        j.output_fn = std::move(output);
        j.command_succeeded = std::move(command_succeeded);
        j.client_only = client_only;
        // Said only once the build was resubmitted: until then the
        // scheduler knows from the client's results (DIST-001 rule 33).
        cj->ClientOnly = client_only && s_->resubmitted;
        if (s_->fatal) {
            j.final = true;
            j.result.state = pb::JobState::FAILED;
            j.result.error = std::format("{}: {}", str(description->Name), *s_->fatal);
            return id;
        }
        // A job whose description alone is over the limit can't be sent
        // (DIST-004): it fails, and nothing is sent for it.
        if (std::size_t n = SubmitEnvelope + submittedSize(*cj); n > MaxMessageBytes) {
            j.final = true;
            j.result.state = pb::JobState::FAILED;
            j.result.error = std::format("{}: its description is {} bytes, over the scheduler's message limit of {} bytes (16 MiB)", str(description->Name),
                                         n, MaxMessageBytes);
            return id;
        }
    }
    e.Jobs = make_ptr<pb::SubmitJobs>();
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), cj);
    s_->send(std::move(e), true);
    return id;
}

void RemoteBuild::InputsReady(std::uint64_t job) {
    {
        std::lock_guard g(s_->mu);
        auto it = s_->jobs.find(job);
        if (it == s_->jobs.end() || it->second.final) return;
        it->second.inputs_ready = true;
    }
    pb::ClientEvent e;
    e.InputsReady = make_ptr<pb::InputsReady>();
    e.InputsReady->JobIds = gopp::append(std::move(e.InputsReady->JobIds), static_cast<std::uint64_t>(job));
    s_->send(std::move(e), true);
}

RemoteResult RemoteBuild::Wait(std::uint64_t job) {
    std::lock_guard g(s_->mu);
    for (;;) {
        auto& j = s_->jobs.at(job);
        if (j.final) return j.result;
        if (j.client_pending) {
            j.client_pending = false;
            RemoteResult r;
            r.client_attempt = j.client_attempt;
            return r;
        }
        s_->cond.Wait();
    }
}

std::optional<ident::Digest> RemoteBuild::KnownToolchain(std::size_t i) {
    std::lock_guard g(s_->mu);
    if (i >= s_->choices.size() || s_->choices[i].identity.size() != ident::Digest{}.size()) return std::nullopt;
    ident::Digest d;
    std::memcpy(d.data(), s_->choices[i].identity.data(), d.size());
    return d;
}

std::optional<ident::Digest> RemoteBuild::KnownClangTidy(std::size_t i) {
    std::lock_guard g(s_->mu);
    if (i >= s_->choices.size() || s_->choices[i].clang_tidy.size() != ident::Digest{}.size()) return std::nullopt;
    ident::Digest d;
    std::memcpy(d.data(), s_->choices[i].clang_tidy.data(), d.size());
    return d;
}

const std::vector<RemoteToolchainRequest>& RemoteBuild::Requests() const { return s_->o.toolchains; }

RemoteLoad RemoteBuild::Load() {
    std::lock_guard g(s_->mu);
    RemoteLoad l;
    l.last_event_seq = s_->lastEvent;
    l.connection = s_->connections;
    for (const auto& [id, j] : s_->jobs) {
        if (j.final || !j.on_client || !j.description) continue;
        std::int64_t cpus = 1, memory = 0;
        if (j.description->Execution && j.description->Execution->Resources) {
            cpus = std::max<std::int64_t>(1, j.description->Execution->Resources->Cpus);
            if (j.description->Execution->Resources->Memory) memory = static_cast<std::int64_t>(*j.description->Execution->Resources->Memory);
        }
        l.cpus += cpus;
        l.memory += memory;
    }
    return l;
}

void RemoteBuild::Offer(const RemoteOffer& offer) {
    pb::ClientEvent e;
    auto& o = e.Offer = make_ptr<pb::ClientOffer>();
    o->Platform = make_ptr<pb::Platform>();
    o->Platform->Os = gopp::string(offer.os);
    o->Platform->Arch = gopp::string(offer.arch);
    o->FreeCpus = offer.free_cpus;
    o->FreeMemory = offer.free_memory;
    for (const auto& t : offer.toolchains) {
        o->Toolchains = gopp::append(std::move(o->Toolchains), bytes(std::string_view(reinterpret_cast<const char*>(t.data()), t.size())));
    }
    for (const auto& t : offer.clang_tidies) {
        o->ClangTidies = gopp::append(std::move(o->ClangTidies), bytes(std::string_view(reinterpret_cast<const char*>(t.data()), t.size())));
    }
    for (const auto& c : offer.caps) o->Caps = gopp::append(std::move(o->Caps), gopp::string(c));
    o->LastEventSeq = offer.last_event_seq;
    s_->send(std::move(e), false);
}

namespace {

ptr<pb::ClientAttempt> clientAttempt(std::uint64_t job, std::uint32_t attempt) {
    auto a = make_ptr<pb::ClientAttempt>();
    a->JobId = job;
    a->Attempt = attempt;
    return a;
}

gopp::slice<gopp::byte> digestBytes(const ident::Digest& d) { return bytes(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())); }

}  // namespace

void RemoteBuild::ClientCommandSucceeded(std::uint64_t job, std::uint32_t attempt, const ident::Digest& fingerprint) {
    pb::ClientEvent e;
    e.ClientCommandSucceeded = make_ptr<pb::ClientCommandSucceeded>();
    e.ClientCommandSucceeded->Attempt = clientAttempt(job, attempt);
    e.ClientCommandSucceeded->Fingerprint = digestBytes(fingerprint);
    s_->send(std::move(e), true);
}

void RemoteBuild::ClientResult(std::uint64_t job, std::uint32_t attempt, bool succeeded, const ident::Digest& fingerprint, const std::string& error,
                               std::uint64_t run_ms, std::uint64_t staging_ms, bool local_only) {
    {
        std::lock_guard g(s_->mu);
        auto it = s_->jobs.find(job);
        if (it != s_->jobs.end() && !it->second.final) {
            auto& j = it->second;
            j.final = true;
            j.on_client = false;
            j.result.state = succeeded ? pb::JobState::SUCCEEDED : pb::JobState::FAILED;
            j.result.fingerprint = fingerprint;
            j.result.error = error;
            j.result.run_ms = run_ms;
            j.result.staging_ms = staging_ms;
        }
    }
    pb::ClientEvent e;
    e.ClientResult = make_ptr<pb::ClientJobResult>();
    auto& r = *e.ClientResult;
    r.Attempt = clientAttempt(job, attempt);
    r.State = succeeded ? pb::JobState::SUCCEEDED : pb::JobState::FAILED;
    r.Fingerprint = digestBytes(fingerprint);
    r.Error = gopp::string(error);
    r.RunMs = run_ms;
    r.StagingMs = staging_ms;
    r.LocalOnly = local_only;
    s_->send(std::move(e), true);
    s_->cond.Broadcast();
}

void RemoteBuild::ClientReturned(std::uint64_t job, std::uint32_t attempt, const std::string& cause) {
    {
        std::lock_guard g(s_->mu);
        auto it = s_->jobs.find(job);
        if (it != s_->jobs.end() && it->second.client_attempt == attempt) {
            it->second.on_client = false;
            it->second.client_pending = false;
        }
    }
    pb::ClientEvent e;
    e.ClientReturned = make_ptr<pb::ClientJobReturned>();
    e.ClientReturned->Attempt = clientAttempt(job, attempt);
    e.ClientReturned->Cause = gopp::string(cause);
    s_->send(std::move(e), true);
}

void RemoteBuild::Stop(bool cancel_running) {
    pb::ClientEvent e;
    e.Stop = make_ptr<pb::StopBuild>();
    e.Stop->CancelRunning = cancel_running;
    s_->send(std::move(e), true);
}

void RemoteBuild::Finish() {
    ptr<Stream> s;
    {
        std::lock_guard sending(s_->sendMu);
        {
            std::lock_guard g(s_->mu);
            if (s_->finishing) return;
            s_->finishing = true;
            s = s_->stream;
            if (s) {
                pb::ClientEvent e;
                e.Seq = ++s_->seq;
                e.Finish = make_ptr<pb::FinishBuild>();
                s->Send(e);
                s->CloseSend();
            }
        }
    }
    s_->cond.Broadcast();
    // The scheduler closes the stream once it has the finish; not waited
    // for longer than an answer may take.
    auto until = std::chrono::steady_clock::now() + s_->o.answer_timeout;
    for (;;) {
        {
            std::lock_guard g(s_->mu);
            if (s_->readerDone || !s) break;
        }
        if (std::chrono::steady_clock::now() >= until) break;
        gopp::time::Sleep(gopp::time::Millisecond * 10);
    }
}

}  // namespace jolt::dist
