#include "ident/run.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace jolt::ident {

std::optional<std::string> Output(const std::vector<std::string>& argv, const OutputOptions& opts) {
    if (opts.wait_status) *opts.wait_status = -1;
    if (argv.empty()) return std::nullopt;
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) return std::nullopt;
    // stderr into a file of its own, read back once it exited.
    std::FILE* errFile = !opts.with_stderr && opts.stderr_text ? std::tmpfile() : nullptr;
    struct CloseErr {
        std::FILE* f;
        ~CloseErr() {
            if (f) std::fclose(f);
        }
    } closeErr{errFile};

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    std::string in = opts.stdin_file.empty() ? std::string("/dev/null") : opts.stdin_file.string();
    std::string outFile = opts.stdout_file.string();
    posix_spawn_file_actions_addopen(&fa, 0, in.c_str(), O_RDONLY, 0);
    if (!outFile.empty()) posix_spawn_file_actions_addopen(&fa, 1, outFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    else posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    if (opts.with_stderr) posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
    else if (errFile) posix_spawn_file_actions_adddup2(&fa, ::fileno(errFile), 2);
    else posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    std::string dir = opts.dir.string();
    if (!dir.empty()) posix_spawn_file_actions_addchdir_np(&fa, dir.c_str());

    std::vector<std::string> envStore;
    for (char** e = environ; !opts.only_env && *e; ++e) {
        std::string_view kv(*e);
        auto eq = kv.find('=');
        bool replaced = false;
        for (const auto& [k, v] : opts.env) replaced = replaced || kv.substr(0, eq) == k;
        for (const auto& k : opts.unset) replaced = replaced || kv.substr(0, eq) == k;
        if (!replaced) envStore.emplace_back(kv);
    }
    for (const auto& [k, v] : opts.env) envStore.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& e : envStore) envp.push_back(e.data());
    envp.push_back(nullptr);
    std::vector<std::string> argStore = argv;
    std::vector<char*> args;
    for (auto& a : argStore) args.push_back(a.data());
    args.push_back(nullptr);

    pid_t pid = 0;
    int err = ::posix_spawnp(&pid, args[0], &fa, nullptr, args.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    ::close(fds[1]);
    if (err != 0) {
        ::close(fds[0]);
        return std::nullopt;
    }
    std::string out;
    std::array<char, 4096> buf;
    for (;;) {
        ssize_t n = ::read(fds[0], buf.data(), buf.size());
        if (n > 0) out.append(buf.data(), static_cast<std::size_t>(n));
        else if (n == 0 || errno != EINTR) break;
    }
    ::close(fds[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return std::nullopt;
    }
    if (opts.wait_status) *opts.wait_status = status;
    if (errFile) {
        std::rewind(errFile);
        opts.stderr_text->clear();
        for (std::size_t n; (n = std::fread(buf.data(), 1, buf.size(), errFile)) > 0;) opts.stderr_text->append(buf.data(), n);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (opts.failed_output) *opts.failed_output = out;
        return std::nullopt;
    }
    return out;
}

namespace {

// The PT_INTERP of an ELF executable: the dynamic loader it names.
std::optional<std::string> interpreterOf(const std::filesystem::path& exe) {
    std::ifstream f(exe, std::ios::binary);
    unsigned char h[64] = {};
    if (!f.read(reinterpret_cast<char*>(h), sizeof h) || std::memcmp(h, "\x7f" "ELF", 4) != 0 || h[5] != 1) return std::nullopt;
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
        f.seekg(static_cast<std::streamoff>(phoff + k * phentsize));
        if (!f.read(reinterpret_cast<char*>(ph.data()), static_cast<std::streamsize>(phentsize))) return std::nullopt;
        if (u32(ph.data()) != 3) continue;  // PT_INTERP
        std::uint64_t off = is64 ? u64(ph.data() + 8) : u32(ph.data() + 4);
        std::uint64_t size = is64 ? u64(ph.data() + 32) : u32(ph.data() + 16);
        if (size == 0 || size > 4096) return std::nullopt;
        std::string interp(size, '\0');
        f.seekg(static_cast<std::streamoff>(off));
        if (!f.read(interp.data(), static_cast<std::streamsize>(size))) return std::nullopt;
        interp.resize(std::strlen(interp.c_str()));
        return interp;
    }
    return std::nullopt;
}

}  // namespace

std::vector<std::filesystem::path> SharedLibraries(const std::filesystem::path& exe) {
    std::vector<std::filesystem::path> out;
    auto interp = interpreterOf(exe);
    if (!interp) return out;  // static, or not ELF: it needs none
    OutputOptions quiet;
    quiet.with_stderr = false;
    auto text = Output({*interp, "--list", exe.string()}, quiet);
    if (!text) return out;
    // Lines as ldd prints them: "\tlibc.so.6 => /lib/libc.so.6 (0x...)"
    // or "\t/lib64/ld-linux-x86-64.so.2 (0x...)".
    for (std::size_t k = 0; k < text->size();) {
        std::size_t nl = text->find('\n', k);
        std::string line = text->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text->size() : nl + 1;
        std::size_t slash = line.find('/');
        if (slash == std::string::npos) continue;
        std::string path = line.substr(slash, line.find(' ', slash) - slash);
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec) && std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
    }
    return out;
}

}  // namespace jolt::ident
