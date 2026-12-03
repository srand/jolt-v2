#include "ident/run.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/strings.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <string_view>

namespace jolt::ident {

using namespace gopp;

std::optional<std::string> Output(const std::vector<std::string>& argv, const OutputOptions& opts) {
    if (opts.wait_status) *opts.wait_status = -1;
    if (argv.empty()) return std::nullopt;
    std::vector<string> args(argv.begin() + 1, argv.end());
    auto cmd = os::exec::Command(argv[0], std::span<const string>(args));

    // Its stdin, and its stdout if it goes to a file, opened here, as the
    // spawn's file actions opened them: relative to this process's working
    // directory, before the child changes to its own.
    std::string in = opts.stdin_file.empty() ? std::string("/dev/null") : opts.stdin_file;
    auto [stdinFile, ierr] = os::Open(in);
    if (ierr) return std::nullopt;
    cmd->Stdin = stdinFile;
    ptr<os::File> stdoutFile;
    if (!opts.stdout_file.empty()) {
        auto [f, oerr] = os::OpenFile(opts.stdout_file, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
        if (oerr) return std::nullopt;
        stdoutFile = f;
    }
    auto out = make_ptr<strings::Builder>();
    // stderr into a buffer of its own, read once it exited.
    auto errText = !opts.with_stderr && opts.stderr_text ? make_ptr<strings::Builder>() : nullptr;
    if (stdoutFile) cmd->Stdout = stdoutFile;
    else cmd->Stdout = out;
    if (opts.with_stderr) cmd->Stderr = out;
    else if (errText) cmd->Stderr = errText;
    // else /dev/null
    cmd->Dir = opts.dir;

    // The environment: this process's (unless only_env), without what env
    // replaces and unset removes, then env, each key once (the first), as
    // the child's getenv saw it with the spawn.
    std::vector<string> env;
    std::set<std::string, std::less<>> keys;
    if (!opts.only_env) {
        for (const auto& e : os::Environ()) {
            std::string_view kv = e.view();
            std::string_view key = kv.substr(0, kv.find('='));
            bool replaced = false;
            for (const auto& [k, v] : opts.env) replaced = replaced || key == k;
            for (const auto& k : opts.unset) replaced = replaced || key == k;
            if (replaced || !keys.emplace(key).second) continue;
            env.emplace_back(kv);
        }
    }
    for (const auto& [k, v] : opts.env) {
        if (keys.emplace(k).second) env.emplace_back(k + "=" + v);
    }
    cmd->Env = slice<string>::of(std::span<const string>(env));

    auto err = cmd->Run();
    if (stdoutFile) (void)stdoutFile->Close();
    (void)stdinFile->Close();
    if (!cmd->ProcessState) return std::nullopt;  // not started
    const int status = static_cast<int>(cmd->ProcessState->Sys().value);
    if (opts.wait_status) *opts.wait_status = status;
    if (errText) *opts.stderr_text = errText->String().str();
    std::string text = out->String().str();
    if (err || !cmd->ProcessState->Success()) {
        if (opts.failed_output) *opts.failed_output = text;
        return std::nullopt;
    }
    return text;
}

namespace {

// The PT_INTERP of an ELF executable: the dynamic loader it names.
std::optional<std::string> interpreterOf(const std::string& exe) {
    auto [f, err] = os::Open(exe);
    if (err) return std::nullopt;
    // Reads n bytes at off into p; false on an error or a short file.
    auto read = [&](void* p, std::uint64_t n, std::uint64_t off) {
        return !f->ReadAt(std::span<byte>(static_cast<byte*>(p), static_cast<std::size_t>(n)), static_cast<int64>(off)).second;
    };
    unsigned char h[64] = {};
    if (!read(h, sizeof h, 0) || std::memcmp(h, "\x7f" "ELF", 4) != 0 || h[5] != 1) return std::nullopt;
    bool is64 = h[4] == 2;
    if (!is64 && h[4] != 1) return std::nullopt;
    auto u16 = [](const unsigned char* p) { return std::uint64_t(p[0]) | std::uint64_t(p[1]) << 8; };
    auto u32 = [&](const unsigned char* p) { return u16(p) | u16(p + 2) << 16; };
    auto u64 = [&](const unsigned char* p) { return u32(p) | u32(p + 4) << 32; };
    std::uint64_t phoff = is64 ? u64(h + 0x20) : u32(h + 0x1c);
    std::uint64_t phentsize = is64 ? u16(h + 0x36) : u16(h + 0x2a);
    std::uint64_t phnum = is64 ? u16(h + 0x38) : u16(h + 0x2c);
    if (phentsize < (is64 ? 56u : 32u) || phnum > 4096) return std::nullopt;
    std::vector<unsigned char> ph(phentsize);
    for (std::uint64_t k = 0; k < phnum; ++k) {
        if (!read(ph.data(), phentsize, phoff + k * phentsize)) return std::nullopt;
        if (u32(ph.data()) != 3) continue;  // PT_INTERP
        std::uint64_t off = is64 ? u64(ph.data() + 8) : u32(ph.data() + 4);
        std::uint64_t size = is64 ? u64(ph.data() + 32) : u32(ph.data() + 16);
        if (size == 0 || size > 4096) return std::nullopt;
        std::string interp(size, '\0');
        if (!read(interp.data(), size, off)) return std::nullopt;
        interp.resize(std::strlen(interp.c_str()));
        return interp;
    }
    return std::nullopt;
}

}  // namespace

std::vector<std::string> SharedLibraries(const std::string& exe) {
    std::vector<std::string> out;
    auto interp = interpreterOf(exe);
    if (!interp) return {};  // static, or not ELF: it needs none
    OutputOptions quiet;
    quiet.with_stderr = false;
    auto text = Output({*interp, "--list", exe}, quiet);
    if (!text) return {};
    // Lines as ldd prints them: "\tlibc.so.6 => /lib/libc.so.6 (0x...)"
    // or "\t/lib64/ld-linux-x86-64.so.2 (0x...)".
    for (std::size_t k = 0; k < text->size();) {
        std::size_t nl = text->find('\n', k);
        std::string line = text->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text->size() : nl + 1;
        std::size_t slash = line.find('/');
        if (slash == std::string::npos) continue;
        std::string path = line.substr(slash, line.find(' ', slash) - slash);
        auto [fi, err] = os::Stat(path);
        if (!err && fi->Mode().IsRegular() && std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
    }
    return out;
}

}  // namespace jolt::ident
