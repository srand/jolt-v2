#include "dist/server_config.hpp"

#include "dsl/eval.hpp"
#include "dsl/parser.hpp"

#include <cerrno>
#include <charconv>
#include <climits>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

namespace jolt::dist {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view Settings =
    "listen, certificate, key, token_store, retention, worker_timeout, no_worker_wait, max_returns and heartbeat";

struct Fail {
    dsl::Error err;
};

class Loader {
public:
    Loader(const dsl::File& f, fs::path dir) : f_(f), dir_(std::move(dir)), ctx_{f.path, {}, nullptr} {}

    SchedulerFileConfig Load() {
        const dsl::Stmt* block = nullptr;
        for (const auto& s : f_.stmts) {
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "scheduler" && !s.label) {
                if (block) fail(s.pos, std::format("there is more than one scheduler block; the first is on line {}", block->pos.line));
                block = &s;
            } else {
                fail(s.pos, "the file holds one scheduler { ... } block");
            }
        }
        if (!block) fail(dsl::Pos{1, 1}, "the file has no scheduler { ... } block");
        SchedulerFileConfig c;
        for (const auto& s : block->body->stmts) {
            if (s.kind != dsl::Stmt::Kind::assign || s.target.size() != 1 || s.op != "=") {
                fail(s.pos, std::format("the scheduler block holds only settings: {}", Settings));
            }
            const std::string& key = s.target[0];
            if (key == "listen") {
                c.listen = string(s);
            } else if (key == "certificate") {
                c.certificate = path(s);
            } else if (key == "key") {
                c.key = path(s);
            } else if (key == "token_store") {
                c.token_store = path(s);
            } else if (key == "retention") {
                c.cluster.retention = duration(s);
            } else if (key == "worker_timeout") {
                c.cluster.worker_timeout = duration(s);
            } else if (key == "no_worker_wait") {
                c.cluster.no_worker_wait = duration(s);
            } else if (key == "heartbeat") {
                c.cluster.heartbeat_interval = duration(s);
            } else if (key == "max_returns") {
                dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::integer));
                if (v.i < 0 || v.i > INT_MAX) fail(s.value->pos, "max_returns must be 0 or more");
                c.cluster.max_returns = static_cast<int>(v.i);
            } else {
                fail(s.pos, std::format("unknown setting \"{}\"; the scheduler block holds {}", key, Settings));
            }
        }
        return c;
    }

private:
    const dsl::File& f_;
    fs::path dir_;
    dsl::EvalContext ctx_;

    [[noreturn]] void fail(dsl::Pos pos, std::string msg) const { throw Fail{dsl::Error{f_.path, pos, std::move(msg)}}; }

    dsl::Value eval(const dsl::Expr& e, const dsl::ValueType& t) const {
        auto r = dsl::Evaluate(e, dsl::Scope(), ctx_, t);
        if (auto* err = std::get_if<dsl::EvalError>(&r)) throw Fail{*err};
        return std::get<dsl::Value>(r);
    }

    std::string string(const dsl::Stmt& s) const {
        dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::string));
        if (!v.IsPlainString()) fail(s.value->pos, std::format("{} can't contain placeholders", s.target[0]));
        std::string out = v.Plain();
        if (out.empty()) fail(s.value->pos, std::format("{} can't be empty", s.target[0]));
        return out;
    }

    fs::path path(const dsl::Stmt& s) const {
        fs::path p = string(s);
        return p.is_absolute() ? p : dir_ / p;
    }

    Clock::duration duration(const dsl::Stmt& s) const {
        dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::duration));
        if (v.i <= 0) fail(s.value->pos, std::format("{} must be more than 0 s", s.target[0]));
        return std::chrono::seconds(v.i);
    }
};

}  // namespace

std::variant<SchedulerFileConfig, std::string> LoadSchedulerConfig(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::format("can't read the configuration file {}: {}", file.string(), std::strerror(errno));
    std::stringstream ss;
    ss << in.rdbuf();
    dsl::SourceFile src{file.string(), ss.str(), dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return parsed.error->String();
    try {
        return Loader(*parsed.file, fs::absolute(file).parent_path()).Load();
    } catch (const Fail& f) {
        return f.err.String();
    }
}

std::optional<std::string> CheckSchedulerConfig(const SchedulerFileConfig& c, const fs::path& file) {
    if (!c.certificate && !c.key) {
        return std::format("{}: the certificate and key are missing: set certificate and key to the PEM files of the "
                           "scheduler's certificate chain and private key",
                           file.string());
    }
    if (!c.certificate) {
        return std::format("{}: the certificate is missing: set certificate to the PEM file of the scheduler's certificate chain",
                           file.string());
    }
    if (!c.key) return std::format("{}: the key is missing: set key to the PEM file of the scheduler's private key", file.string());
    return std::nullopt;
}

std::optional<std::chrono::seconds> ParseDuration(std::string_view s) {
    std::int64_t n = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || p == s.data() || n <= 0) return std::nullopt;
    std::string_view unit = s.substr(static_cast<std::size_t>(p - s.data()));
    while (unit.starts_with(' ')) unit.remove_prefix(1);
    std::int64_t factor = 0;
    if (unit == "s") factor = 1;
    else if (unit == "min") factor = 60;
    else if (unit == "h") factor = 3600;
    else return std::nullopt;
    if (n > INT64_MAX / factor) return std::nullopt;
    return std::chrono::seconds(n * factor);
}

}  // namespace jolt::dist
