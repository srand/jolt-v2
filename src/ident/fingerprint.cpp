#include "ident/fingerprint.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>

namespace jolt::ident {

namespace fs = std::filesystem;

std::variant<FileId, std::string> IdentifyFile(const fs::path& root, const std::string& rel) {
    std::error_code ec;
    fs::path p = root / rel;
    fs::file_status st = fs::symlink_status(p, ec);
    if (ec || !fs::exists(st)) return std::format("{}: no such file", rel);
    FileId id;
    id.path = rel;
    if (fs::is_symlink(st)) {
        id.link_target = fs::read_symlink(p, ec).generic_string();
        if (ec) return std::format("{}: can't read the symbolic link: {}", rel, ec.message());
        return id;
    }
    if (!fs::is_regular_file(st)) return std::format("{}: not a file", rel);
    auto h = HashFile(p);
    if (!h) return std::format("{}: can't read the file", rel);
    id.content = *h;
#if defined(_WIN32)
    id.executable = false;  // Windows has no executable bit (IDENT-001)
#else
    id.executable = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
#endif
    return id;
}

void EncodeValue(Encoder& e, const dsl::Value& v) {
    using K = dsl::Value::Kind;
    switch (v.kind) {
    case K::string:
        e.String("string");
        e.List(v.segments.size());
        for (const auto& s : v.segments) {
            e.Int(static_cast<int>(s.kind));
            e.String(s.text);
            e.String(s.producer);
        }
        return;
    case K::boolean: e.String("bool"); e.Bool(v.b); return;
    case K::integer: e.String("int"); e.Int(v.i); return;
    case K::size: e.String("size"); e.Int(v.i); return;
    case K::duration: e.String("duration"); e.Int(v.i); return;
    case K::path: e.String("path"); e.String(v.text); e.String(v.producer); return;
    case K::placeholder: e.String("placeholder"); e.String(v.text); return;
    case K::list:
        e.String("list");
        e.List(v.items.size());
        for (const auto& item : v.items) EncodeValue(e, item);
        return;
    case K::map:
        e.String("map");
        e.List(v.entries.size());
        for (const auto& [k, item] : v.entries) {
            e.String(k);
            EncodeValue(e, item);
        }
        return;
    }
}

namespace {

void encodeFile(Encoder& e, const FileId& f) {
    e.String(f.path);
    if (f.link_target) {
        e.String("link");
        e.String(*f.link_target);
    } else {
        e.String("file");
        e.Bytes(f.content);
        e.Bool(f.executable);
    }
}

// Every file below dir, identified relative to dir, sorted by path.
// Symbolic links are identified by their target and never followed.
std::variant<std::vector<FileId>, std::string> filesBelow(const fs::path& dir) {
    std::vector<FileId> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;  // a default include directory that doesn't exist counts as empty
    std::vector<std::string> todo{""};
    while (!todo.empty()) {
        std::string rel = todo.back();
        todo.pop_back();
        fs::path here = rel.empty() ? dir : dir / rel;
        std::error_code lec;
        fs::directory_iterator it(here, lec);
        if (lec) return std::format("{}: {}", here.string(), lec.message());
        for (fs::directory_iterator end; it != end;) {
            std::string name = it->path().filename().string();
            std::string child = rel.empty() ? name : rel + "/" + name;
            std::error_code sec;
            fs::file_status st = fs::symlink_status(it->path(), sec);
            if (sec) return std::format("{}: {}", it->path().string(), sec.message());
            if (st.type() == fs::file_type::directory) {
                todo.push_back(child);
            } else {
                auto id = IdentifyFile(dir, child);
                if (auto* e = std::get_if<std::string>(&id)) return std::format("{}/{}", dir.string(), *e);
                out.push_back(std::get<FileId>(id));
            }
            std::error_code iec;
            it.increment(iec);
            if (iec) return std::format("{}: {}", here.string(), iec.message());
        }
    }
    std::sort(out.begin(), out.end(), [](const FileId& a, const FileId& b) { return a.path < b.path; });
    return out;
}

}  // namespace

std::variant<Digest, std::string> ToolchainIdentity(const ToolchainSpec& spec) {
    Hasher h;
    Encoder e(h);
    e.Field("toolchain");
    e.String(spec.kind);
    e.String(spec.version);
    e.List(spec.programs.size());
    for (const auto& p : spec.programs) {
        auto d = HashFile(p);
        if (!d) return std::format("{}: can't read the toolchain program", p.string());
        e.String(p.filename().string());
        e.Bytes(*d);
    }
    std::vector<fs::path> dirs = spec.include_dirs;
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
    e.List(dirs.size());
    for (const auto& dir : dirs) {
        auto files = filesBelow(dir);
        if (auto* err = std::get_if<std::string>(&files)) return *err;
        const auto& list = std::get<std::vector<FileId>>(files);
        e.List(list.size());
        for (const auto& f : list) encodeFile(e, f);
    }
    e.List(spec.runtime_files.size());
    for (const auto& p : spec.runtime_files) {
        auto d = HashFile(p);
        if (!d) return std::format("{}: can't read the runtime file", p.string());
        e.String(p.filename().string());
        e.Bytes(*d);
    }
    return h.Final();
}

namespace {

// Every file a toolchain's identity covers, with its size and modification time.
std::string statSignature(const ToolchainSpec& spec) {
    std::string sig = spec.kind + "\n" + spec.version + "\n";
    auto add = [&](const fs::path& p) {
        std::error_code ec;
        auto st = fs::symlink_status(p, ec);
        auto size = fs::is_regular_file(st) ? fs::file_size(p, ec) : 0;
        auto mtime = fs::last_write_time(p, ec).time_since_epoch().count();
        sig += std::format("{} {} {}\n", p.string(), size, mtime);
    };
    for (const auto& p : spec.programs) add(p);
    for (const auto& p : spec.runtime_files) add(p);
    std::vector<fs::path> dirs = spec.include_dirs;
    if (spec.sysroot) dirs.push_back(*spec.sysroot);
    for (const auto& d : dirs) {
        std::error_code ec;
        std::vector<fs::path> todo{d};
        while (!todo.empty()) {
            fs::path cur = todo.back();
            todo.pop_back();
            for (fs::directory_iterator it(cur, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code sec;
                auto st = fs::symlink_status(it->path(), sec);
                if (st.type() == fs::file_type::directory) todo.push_back(it->path());
                else add(it->path());
            }
        }
    }
    return sig;
}

}  // namespace

std::variant<Digest, std::string> CachedToolchainIdentity(const ToolchainSpec& spec, const fs::path& dir) {
    std::string sig = statSignature(spec);
    fs::path file = dir / "toolchains" / Hex(HashBytes(sig));
    std::error_code ec;
    if (std::ifstream f(file); f) {
        std::string hex;
        f >> hex;
        if (hex.size() == 64) {
            Digest d;
            for (std::size_t k = 0; k < 32; ++k) d[k] = static_cast<std::uint8_t>(std::stoi(hex.substr(2 * k, 2), nullptr, 16));
            return d;
        }
    }
    auto id = ToolchainIdentity(spec);
    if (auto* d = std::get_if<Digest>(&id)) {
        fs::create_directories(file.parent_path(), ec);
        std::ofstream(file) << Hex(*d) << "\n";
    }
    return id;
}

namespace {

// The output of a command, with stderr; nothing if it can't be run.
std::optional<std::string> capture(const std::string& cmd) {
    FILE* f = ::popen((cmd + " 2>&1").c_str(), "r");
    if (!f) return std::nullopt;
    std::string out;
    std::array<char, 4096> buf;
    while (std::size_t n = std::fread(buf.data(), 1, buf.size(), f)) out.append(buf.data(), n);
    if (::pclose(f) != 0) return std::nullopt;
    return out;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    std::size_t k = s.find_first_not_of(' ');
    return k == std::string::npos ? std::string() : s.substr(k);
}

std::string quote(const fs::path& p) { return "'" + p.string() + "'"; }

}  // namespace

// A program's real path: as given if it contains a directory, otherwise
// found on PATH; symbolic links resolved.
std::optional<fs::path> resolveProgram(const fs::path& prog) {
    std::error_code ec;
    if (prog.has_parent_path()) {
        if (!fs::is_regular_file(prog, ec)) return std::nullopt;
        return fs::canonical(prog, ec);
    }
    const char* path = std::getenv("PATH");
    if (!path) return std::nullopt;
    std::string p = path;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        fs::path cand = fs::path(p.substr(k, colon - k)) / prog;
        if (colon > k && fs::is_regular_file(cand, ec)) return fs::canonical(cand, ec);
        k = colon + 1;
    }
    return std::nullopt;
}

std::variant<ToolchainSpec, std::string> DiscoverGnuToolchain(const std::string& kind, const fs::path& driver) {
    auto resolved = resolveProgram(driver);
    if (!resolved) return std::format("{}: the compiler isn't found", driver.string());
    const fs::path cxx = *resolved;
    ToolchainSpec spec;
    spec.kind = kind;
    auto version = capture(quote(cxx) + (kind == "gcc" ? " -dumpfullversion" : " -dumpversion"));
    if (!version) return std::format("{}: can't ask the compiler for its version", cxx.string());
    spec.version = trim(*version);
    spec.programs.push_back(cxx);
    if (kind == "gcc") {
        for (const char* prog : {"cc1", "cc1plus", "collect2", "as", "ld"}) {
            auto p = capture(quote(cxx) + " -print-prog-name=" + prog);
            if (!p) continue;
            fs::path path = trim(*p);
            std::error_code ec;
            if (path.is_absolute() && fs::is_regular_file(path, ec)) spec.programs.push_back(fs::canonical(path, ec));
        }
    }
    auto v = capture(quote(cxx) + " -E -v -x c++ /dev/null -o /dev/null");
    if (!v) return std::format("{}: can't ask the compiler for its include directories", cxx.string());
    bool in = false;
    std::size_t k = 0;
    while (k < v->size()) {
        std::size_t nl = v->find('\n', k);
        std::string line = v->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? v->size() : nl + 1;
        if (line.starts_with("#include <...> search starts here:")) {
            in = true;
        } else if (line.starts_with("End of search list.")) {
            in = false;
        } else if (in) {
            std::string dir = trim(line);
            if (dir.ends_with(" (framework directory)")) dir = dir.substr(0, dir.size() - 22);
            std::error_code ec;
            spec.include_dirs.push_back(fs::weakly_canonical(dir, ec));
        }
    }
    for (const char* rt : {"libstdc++.so", "libc++.so", "libc.so", "libm.so", "crt1.o", "crti.o", "crtn.o", "libgcc.a", "libgcc_s.so"}) {
        auto p = capture(quote(cxx) + " -print-file-name=" + rt);
        if (!p) continue;
        fs::path path = trim(*p);
        std::error_code ec;
        if (path.is_absolute() && fs::is_regular_file(path, ec)) spec.runtime_files.push_back(fs::canonical(path, ec));
    }
    return spec;
}

Digest Fingerprint(const JobInfluences& j) {
    Hasher h;
    Encoder e(h);
    e.Field("jolt-fingerprint");
    e.Int(j.format_version);
    e.Field("kind");
    e.String(j.kind);
    e.Field("task");
    e.String(j.task);
    e.Field("params");
    e.List(j.params.size());
    for (const auto& [k, v] : j.params) {
        e.String(k);
        EncodeValue(e, v);
    }
    e.Field("config");
    auto reads = j.config_reads;
    std::sort(reads.begin(), reads.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    e.List(reads.size());
    for (const auto& [k, v] : reads) {
        e.String(k);
        EncodeValue(e, v);
    }
    e.Field("target");
    e.String(j.target_os);
    e.String(j.target_arch);
    e.Field("toolchain");
    e.Bytes(j.toolchain);
    e.Field("inputs");
    auto inputs = j.inputs;
    std::sort(inputs.begin(), inputs.end(), [](const FileId& a, const FileId& b) { return a.path < b.path; });
    e.List(inputs.size());
    for (const auto& f : inputs) encodeFile(e, f);
    e.Field("generated");
    auto gen = j.generated;
    std::sort(gen.begin(), gen.end(), [](const GeneratedInput& a, const GeneratedInput& b) {
        return std::pair(Hex(a.producer), a.path) < std::pair(Hex(b.producer), b.path);
    });
    e.List(gen.size());
    for (const auto& g : gen) {
        e.Bytes(g.producer);
        e.String(g.path);
    }
    e.Field("run");
    e.List(j.run.size());
    for (const auto& arg : j.run) {
        e.List(arg.size());
        for (const auto& p : arg) {
            e.Int(static_cast<int>(p.kind));
            e.String(p.text);
            if (p.kind == ArgPart::Kind::generated) e.Bytes(p.producer);
        }
    }
    e.Field("outputs");
    e.List(j.outputs.size());
    for (const auto& o : j.outputs) e.String(o);
    e.Field("env");
    auto env = j.env;
    std::sort(env.begin(), env.end());
    e.List(env.size());
    for (const auto& [k, v] : env) {
        e.String(k);
        e.String(v);
    }
    e.Field("hosts");
    auto hosts = j.hosts;
    std::sort(hosts.begin(), hosts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    e.List(hosts.size());
    for (const auto& [k, d] : hosts) {
        e.String(k);
        e.Bytes(d);
    }
    return h.Final();
}

}  // namespace jolt::ident
