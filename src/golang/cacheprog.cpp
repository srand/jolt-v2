#include "golang/cacheprog.hpp"
#include "files/paths.hpp"

#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/hex.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <optional>
#include <set>

namespace jolt::golang {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
namespace json = gopp::json;

namespace {

constexpr std::size_t hashSize = 32;  // cmd/go/internal/cache.HashSize: SHA-256
constexpr std::size_t hexSize = 2 * hashSize;
// "v1 <action> <output> <size> <time>\n"
constexpr std::size_t entrySize = 2 + 1 + hexSize + 1 + hexSize + 1 + 20 + 1 + 20 + 1;

// cmd/go/internal/cacheprog.Request; ObjectID is the OutputID of older gos.
struct Request {
    gopp::int64 ID = 0;
    gopp::string Command;
    gopp::slice<gopp::byte> ActionID;
    gopp::slice<gopp::byte> OutputID;
    gopp::slice<gopp::byte> ObjectID;
    gopp::int64 BodySize = 0;
};

// cmd/go/internal/cacheprog.Response.
struct Response {
    gopp::int64 ID = 0;
    [[= json::tag(",omitempty")]] gopp::string Err;
    [[= json::tag(",omitempty")]] std::vector<gopp::string> KnownCommands;
    [[= json::tag(",omitempty")]] bool Miss = false;
    [[= json::tag(",omitempty")]] gopp::slice<gopp::byte> OutputID;
    [[= json::tag(",omitempty")]] gopp::int64 Size = 0;
    [[= json::tag(",omitempty")]] std::optional<gopp::time::Time> Time;
    [[= json::tag(",omitempty")]] gopp::string DiskPath;
};

// A response to the request id, with an error if err isn't empty.
Response response(gopp::int64 id, std::string err = {}) {
    Response r;
    r.ID = id;
    r.Err = gopp::string(err);
    return r;
}

std::string hexOf(std::span<const gopp::byte> b) { return gopp::hex::EncodeToString(b).str(); }

// The lines of in, read as they come.
class Lines {
public:
    explicit Lines(gopp::io::Reader& in) : in_(in) {}

    // The next line without its "\n"; nothing at the end of the input.
    std::optional<std::string> Next() {
        std::size_t scanned = pos_;
        for (;;) {
            if (auto nl = buf_.find('\n', scanned); nl != std::string::npos) {
                std::string line = buf_.substr(pos_, nl - pos_);
                pos_ = nl + 1;
                if (pos_ > (1u << 20) && pos_ * 2 > buf_.size()) {
                    buf_.erase(0, pos_);
                    pos_ = 0;
                }
                return line;
            }
            scanned = buf_.size();
            if (eof_) {
                if (pos_ == buf_.size()) return std::nullopt;
                std::string line = buf_.substr(pos_);
                pos_ = buf_.size();
                return line;
            }
            std::array<gopp::byte, 65536> chunk;
            auto [n, err] = in_.Read(std::span<gopp::byte>(chunk.data(), chunk.size()));
            buf_.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(n));
            if (err) eof_ = true;
        }
    }

private:
    gopp::io::Reader& in_;
    std::string buf_;
    std::size_t pos_ = 0;
    bool eof_ = false;
};

// A decimal right-aligned in 20 characters, as the entries hold sizes and
// times; nothing if it isn't one.
std::optional<gopp::int64> paddedNumber(std::string_view s) {
    std::size_t k = 0;
    while (k < s.size() && s[k] == ' ') ++k;
    gopp::int64 v = 0;
    auto [end, ec] = std::from_chars(s.data() + k, s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size() || k == s.size() || v < 0) return std::nullopt;
    return v;
}

struct Hit {
    gopp::slice<gopp::byte> output;
    gopp::int64 size = 0;
    gopp::int64 time = 0;  // Unix nanoseconds
    std::string path;      // the output's file
};

// The action's entry in the cache dir, as go's DiskCache reads it, without
// its output's path; nothing if the cache hasn't one.
std::optional<Hit> entryOf(const std::string& dir, const std::string& action) {
    auto [data, err] = gos::ReadFile(filepath::Join(dir, action.substr(0, 2), action + "-a").str());
    if (err || data.size() != entrySize) return std::nullopt;
    std::string_view e(reinterpret_cast<const char*>(data.data()), data.size());
    const std::size_t outAt = 3 + hexSize + 1, sizeAt = outAt + hexSize + 1, timeAt = sizeAt + 20 + 1;
    if (!e.starts_with("v1 ") || e[outAt - 1] != ' ' || e[sizeAt - 1] != ' ' || e[timeAt - 1] != ' ' || e[entrySize - 1] != '\n') return std::nullopt;
    auto [id, iderr] = gopp::hex::DecodeString(e.substr(3, hexSize));
    if (iderr || hexOf(id) != action) return std::nullopt;
    auto [out, oerr] = gopp::hex::DecodeString(e.substr(outAt, hexSize));
    if (oerr || out.size() != hashSize) return std::nullopt;
    auto size = paddedNumber(e.substr(sizeAt, 20));
    auto time = paddedNumber(e.substr(timeAt, 20));
    if (!size || !time) return std::nullopt;
    return Hit{out, *size, *time, {}};
}

// The file of the output in dir, if it has one of the size.
std::optional<std::string> outputIn(const std::string& dir, const std::string& output, gopp::int64 size) {
    std::string p = filepath::Join(dir, output.substr(0, 2), output + "-d").str();
    auto [info, err] = gos::Stat(p);
    if (err || info->IsDir() || info->Size() != size) return std::nullopt;
    return p;
}

class Server {
public:
    Server(gopp::io::Writer& out, const CacheProgOptions& o) : out_(out), o_(o) {
        for (auto& c : o_.caches) c = absolute(c);
        o_.dir = absolute(o_.dir);
    }

    void Respond(const Response& r) {
        auto [data, err] = json::Marshal(r);
        if (err) return;
        std::string line(gopp::asStringView(data));
        line += '\n';
        (void)gopp::io::WriteString(out_, line);
    }

    Response Get(const Request& q) {
        Response r = response(q.ID);
        if (q.ActionID.size() != hashSize) {
            r.Miss = true;
            return r;
        }
        const std::string action = hexOf(q.ActionID);
        // The read-only caches first, then the job's own. Outputs are named
        // by their contents, and a go.depcache output holds only the files
        // it added to the go.stdcache's: an entry's output may be in
        // another of the caches, as in their union.
        std::vector<std::string> dirs = o_.caches;
        dirs.push_back(o_.dir);
        for (const auto& dir : dirs) {
            auto h = entryOf(dir, action);
            if (!h) continue;
            const std::string output = hexOf(h->output);
            auto path = outputIn(dir, output, h->size);
            for (std::size_t k = 0; !path && k < dirs.size(); ++k) path = outputIn(dirs[k], output, h->size);
            if (!path) continue;
            h->path = *path;
            return hit(r, *h);
        }
        r.Miss = true;
        return r;
    }

    // The put of q, whose body is body: its output, then its entry, in the
    // job's own cache.
    Response Put(const Request& q, std::span<const gopp::byte> body) {
        Response r = response(q.ID);
        const auto& outputID = q.OutputID.size() ? q.OutputID : q.ObjectID;
        if (q.ActionID.size() != hashSize || outputID.size() != hashSize) {
            r.Err = "a put needs an ActionID and an OutputID of 32 bytes";
            return r;
        }
        const std::string action = hexOf(q.ActionID), output = hexOf(outputID);
        const std::string outPath = filepath::Join(o_.dir, output.substr(0, 2), output + "-d").str();
        for (const auto& sub : {action.substr(0, 2), output.substr(0, 2)}) {
            if (made_.contains(sub)) continue;
            if (auto err = gos::MkdirAll(filepath::Join(o_.dir, sub), 0777)) {
                r.Err = gopp::string(std::format("can't create {}: {}", filepath::Join(o_.dir, sub).str(), err->Error().view()));
                return r;
            }
            made_.insert(sub);
        }
        auto [info, serr] = gos::Stat(outPath);
        if (serr || info->Size() != static_cast<gopp::int64>(body.size())) {
            if (auto err = gos::WriteFile(outPath, body, 0666)) {
                r.Err = gopp::string(std::format("can't write {}: {}", outPath, err->Error().view()));
                return r;
            }
        }
        const std::string entry =
            std::format("v1 {} {} {:>20} {:>20}\n", action, output, body.size(), gopp::time::Now().UnixNano());
        const std::string entryPath = filepath::Join(o_.dir, action.substr(0, 2), action + "-a").str();
        if (auto err = gos::WriteFile(entryPath, entry, 0666)) {
            r.Err = gopp::string(std::format("can't write {}: {}", entryPath, err->Error().view()));
            return r;
        }
        r.DiskPath = gopp::string(outPath);
        return r;
    }

private:
    gopp::io::Writer& out_;
    CacheProgOptions o_;
    std::set<std::string> made_;  // the subdirectories of dir made

    static std::string absolute(const std::string& p) {
        auto [a, err] = filepath::Abs(p);
        return err ? p : a.str();
    }

    static Response hit(Response r, const Hit& h) {
        r.OutputID = h.output;
        r.Size = h.size;
        r.Time = gopp::time::Unix(0, h.time).UTC();
        r.DiskPath = gopp::string(h.path);
        return r;
    }
};

}  // namespace

int ServeCacheProg(gopp::io::Reader& in, gopp::io::Writer& out, gopp::io::Writer& err, const CacheProgOptions& o) {
    Server s(out, o);
    Response hello = response(0);
    hello.KnownCommands = {"get", "put", "close"};
    s.Respond(hello);
    Lines lines(in);
    auto fail = [&](const std::string& why) {
        (void)gopp::io::WriteString(err, "jolt-go cacheprog: " + why + "\n");
        return 1;
    };
    while (auto line = lines.Next()) {
        if (line->empty()) continue;
        Request q;
        if (auto e = json::Unmarshal(std::string_view(*line), &q)) return fail(std::format("can't read the request {}: {}", *line, e->Error().view()));
        if (q.Command == "get") {
            s.Respond(s.Get(q));
        } else if (q.Command == "put") {
            gopp::slice<gopp::byte> body;
            if (q.BodySize > 0) {
                // The body: a line of a JSON string of its bytes in base64,
                // after the empty line go writes after the request.
                auto b = lines.Next();
                while (b && b->empty()) b = lines.Next();
                if (!b || b->size() < 2 || b->front() != '"' || b->back() != '"') return fail(std::format("the put {} has no body", q.ID));
                auto [decoded, derr] = gopp::base64::StdEncoding.DecodeString(std::string_view(*b).substr(1, b->size() - 2));
                if (derr) return fail(std::format("the body of the put {} isn't base64: {}", q.ID, derr->Error().view()));
                body = std::move(decoded);
            }
            if (static_cast<gopp::int64>(body.size()) != std::max<gopp::int64>(q.BodySize, 0)) {
                s.Respond(response(q.ID, std::format("the body has {} bytes, not {}", body.size(), q.BodySize)));
                continue;
            }
            s.Respond(s.Put(q, body));
        } else if (q.Command == "close") {
            s.Respond(response(q.ID));
            return 0;
        } else {
            s.Respond(response(q.ID, std::format("unknown command \"{}\"", q.Command.view())));
        }
    }
    return 0;
}

bool HasCacheProg(const std::string& version) {
    // <major>.<minor>, then anything: .<patch>, rc1, beta1.
    int major = 0, minor = 0;
    const char* end = version.data() + version.size();
    auto [m, ec] = std::from_chars(version.data(), end, major);
    if (ec != std::errc() || m == end || *m != '.') return false;
    auto [n, ec2] = std::from_chars(m + 1, end, minor);
    if (ec2 != std::errc()) return false;
    (void)n;
    return major > 1 || (major == 1 && minor >= 24);
}

}  // namespace jolt::golang
