#include "ident/run.hpp"

#include "dsl/rules.hpp"
#include "files/paths.hpp"
#include "ident/macho.hpp"
#include "util/errors.hpp"
#include "util/files.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/strings.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>

namespace jolt::ident {

using namespace gopp;

namespace {

// What a program printed, which a sink of its stdout's and one of its
// stderr's may write at once.
struct Collected {
    sync::Mutex mu;
    std::string text;
};

// A writer of a program's stream: to this process's stdout or stderr
// (pass_stdout, pass_stderr), if echo is set, and into what is collected,
// if into is. An error writing to echo leaves the program writing, and
// what is collected complete.
class Sink final : public io::Writer {
public:
    Sink(os::File* echo, std::shared_ptr<Collected> into) : echo_(echo), into_(std::move(into)) {}
    std::pair<isize, error> Write(std::span<const byte> p) override {
        if (echo_) (void)echo_->Write(p);
        if (into_) {
            std::lock_guard lock(into_->mu);
            into_->text.append(reinterpret_cast<const char*>(p.data()), p.size());
        }
        return {static_cast<isize>(p.size()), nullptr};
    }

private:
    os::File* echo_;
    std::shared_ptr<Collected> into_;
};

}  // namespace

std::optional<std::string> Output(const std::vector<std::string>& argv, const OutputOptions& opts) {
    if (opts.wait_status) *opts.wait_status = -1;
    if (argv.empty()) return std::nullopt;
    std::vector<string> args(argv.begin() + 1, argv.end());
    auto cmd = opts.ctx ? os::exec::CommandContext(opts.ctx, argv[0], std::span<const string>(args))
                        : os::exec::Command(argv[0], std::span<const string>(args));
#if defined(_WIN32)
    // Windows has no process groups to kill: a job object of its own, which
    // it joins before it runs, takes what it starts along when it is killed,
    // and a console process group of its own keeps the console's Ctrl-C
    // away from it, as a process group does on Linux (ENGINE-003 rules 10
    // and 14). Without a job object (it can't be created), the process
    // alone is killed.
    windows::Handle job = 0;
    if (opts.own_group) {
        syscall::SysProcAttr attr;
        attr.CreationFlags = windows::CREATE_NEW_PROCESS_GROUP_;
        if (auto [j, jerr] = windows::CreateJobObject(nullptr, ""); !jerr) job = j;
        attr.JobObject = job;
        cmd->SysProcAttr = attr;
    }
    struct JobHandle {
        windows::Handle h;
        ~JobHandle() {
            if (h) (void)windows::CloseHandle(h);
        }
    } jobHandle{job};
    if (opts.ctx) {
        os::exec::Cmd* c = cmd.get();  // not a ptr: the Cmd holds Cancel
        cmd->Cancel = [c, job]() -> gopp::error {
            if (!c->Process) return nullptr;
            if (job) return windows::TerminateJobObject(job, 1);
            return c->Process->Kill();
        };
    }
#else
    if (opts.own_group) {
        syscall::SysProcAttr attr;
        attr.Setpgid = true;
        cmd->SysProcAttr = attr;
    }
    if (opts.ctx) {
        // The process, and with its own group the programs it started.
        os::exec::Cmd* c = cmd.get();  // not a ptr: the Cmd holds Cancel
        const bool group = opts.own_group;
        cmd->Cancel = [c, group]() -> gopp::error {
            if (!c->Process) return nullptr;
            return syscall::Kill(group ? -c->Process->Pid : c->Process->Pid, syscall::SIGKILL_);
        };
    }
#endif

    // Its stdin, and its stdout if it goes to a file, opened here, as the
    // spawn's file actions opened them: relative to this process's working
    // directory, before the child changes to its own.
    std::string in = opts.stdin_file.empty() ? std::string(os::DevNull) : opts.stdin_file;
    auto [stdinFile, ierr] = os::Open(in);
    if (ierr) return std::nullopt;
    cmd->Stdin = stdinFile;
    ptr<os::File> stdoutFile;
    if (!opts.stdout_file.empty()) {
        auto [f, oerr] = os::OpenFile(opts.stdout_file, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
        if (oerr) return std::nullopt;
        stdoutFile = f;
    }
    // The output, and stderr in a buffer of its own (stderr_text), read
    // once it exited.
    auto out = std::make_shared<Collected>();
    auto errText = !opts.with_stderr && opts.stderr_text ? std::make_shared<Collected>() : nullptr;
    if (!opts.pass_stdout && !opts.pass_stderr) {
        // One writer for both with with_stderr: one pipe, which keeps what
        // the program writes to the two in order.
        auto both = make_ptr<Sink>(nullptr, out);
        if (stdoutFile) cmd->Stdout = stdoutFile;
        else cmd->Stdout = both;
        if (opts.with_stderr) cmd->Stderr = both;
        else if (errText) cmd->Stderr = make_ptr<Sink>(nullptr, errText);
        // else /dev/null
    } else {
        // Each stream on a pipe of its own, or this process's: the two
        // sinks of the output may write at once, under its lock.
        if (stdoutFile) cmd->Stdout = stdoutFile;
        else if (opts.pass_stdout && opts.pass_only) cmd->Stdout = ptr<os::File>(&os::Stdout);
        else cmd->Stdout = make_ptr<Sink>(opts.pass_stdout ? &os::Stdout : nullptr, out);
        auto errInto = opts.with_stderr ? out : errText;
        if (opts.pass_stderr && (opts.pass_only || !errInto)) cmd->Stderr = ptr<os::File>(&os::Stderr);
        else if (errInto) cmd->Stderr = make_ptr<Sink>(opts.pass_stderr ? &os::Stderr : nullptr, errInto);
        // else /dev/null
    }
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
    if (!cmd->ProcessState) {  // not started
        // Where what it prints would have gone.
        if (opts.pass_stderr) (void)os::Stderr.WriteString("can't start " + argv[0] + ": " + util::ErrnoText(err) + "\n");
        return std::nullopt;
    }
#if defined(_WIN32)
    const int status = static_cast<int>(cmd->ProcessState->Sys().ExitCode);  // a wait status is its exit code
#else
    const int status = static_cast<int>(cmd->ProcessState->Sys().value);
#endif
    if (opts.wait_status) *opts.wait_status = status;
    if (errText) *opts.stderr_text = std::move(errText->text);
    std::string text = std::move(out->text);
    if (err || !cmd->ProcessState->Success()) {
        if (opts.failed_output) *opts.failed_output = text;
        return std::nullopt;
    }
    return text;
}

namespace {

// An ELF file's header and program headers, little-endian, 32 or 64 bit,
// read with go++'s os::File (ADR-0021).
class ElfReader {
public:
    explicit ElfReader(const std::string& path) {
        auto [f, err] = os::Open(path);
        if (err) return;
        f_ = f;
        unsigned char h[64] = {};
        if (!read(h, sizeof h, 0) || std::memcmp(h, "\x7f" "ELF", 4) != 0 || h[5] != 1) return;
        is64_ = h[4] == 2;
        if (!is64_ && h[4] != 1) return;
        const std::uint64_t phoff = is64_ ? u64(h + 0x20) : u32(h + 0x1c);
        const std::uint64_t phentsize = is64_ ? u16(h + 0x36) : u16(h + 0x2a);
        const std::uint64_t phnum = is64_ ? u16(h + 0x38) : u16(h + 0x2c);
        if (phentsize < (is64_ ? 56u : 32u) || phnum > 4096) return;
        std::vector<unsigned char> ph(phentsize);
        for (std::uint64_t k = 0; k < phnum; ++k) {
            if (!read(ph.data(), phentsize, phoff + k * phentsize)) return;
            Segment s;
            s.type = static_cast<std::uint32_t>(u32(ph.data()));
            s.offset = is64_ ? u64(ph.data() + 8) : u32(ph.data() + 4);
            s.vaddr = is64_ ? u64(ph.data() + 16) : u32(ph.data() + 8);
            s.filesz = is64_ ? u64(ph.data() + 32) : u32(ph.data() + 16);
            segments_.push_back(s);
        }
        ok_ = true;
    }
    ~ElfReader() {
        if (f_) (void)f_->Close();
    }

    // The dynamic loader PT_INTERP names.
    std::optional<std::string> Interpreter() {
        if (!ok_) return std::nullopt;
        for (const auto& s : segments_) {
            if (s.type != 3) continue;  // PT_INTERP
            if (s.filesz == 0 || s.filesz > 4096) return std::nullopt;
            std::string interp(s.filesz, '\0');
            if (!read(interp.data(), s.filesz, s.offset)) return std::nullopt;
            interp.resize(std::strlen(interp.c_str()));
            return interp;
        }
        return std::nullopt;
    }

    // The names of PT_DYNAMIC's DT_NEEDED entries, in order, from the
    // string table DT_STRTAB locates in a PT_LOAD segment.
    std::vector<std::string> Needed() { return Strings(1); }
    // Its DT_SONAME, if it has one.
    std::optional<std::string> Soname() {
        auto v = Strings(14);
        if (v.empty()) return std::nullopt;
        return v.front();
    }

    // The strings of PT_DYNAMIC's entries of a tag, in order.
    std::vector<std::string> Strings(std::uint64_t wanted) {
        std::vector<std::string> out;
        if (!ok_) return out;
        for (const auto& s : segments_) {
            if (s.type != 2) continue;  // PT_DYNAMIC
            const std::uint64_t entsize = is64_ ? 16 : 8;
            if (s.filesz > (1u << 20)) return out;
            std::vector<unsigned char> dyn(static_cast<std::size_t>(s.filesz));
            if (!read(dyn.data(), s.filesz, s.offset)) return out;
            std::vector<std::uint64_t> needed;
            std::optional<std::uint64_t> strtab;
            std::uint64_t strsz = 0;
            for (std::uint64_t at = 0; at + entsize <= dyn.size(); at += entsize) {
                const std::uint64_t tag = is64_ ? u64(dyn.data() + at) : u32(dyn.data() + at);
                const std::uint64_t val = is64_ ? u64(dyn.data() + at + 8) : u32(dyn.data() + at + 4);
                if (tag == 0) break;  // DT_NULL
                if (tag == wanted) needed.push_back(val);  // DT_NEEDED, DT_SONAME
                if (tag == 5) strtab = val;           // DT_STRTAB, an address
                if (tag == 10) strsz = val;           // DT_STRSZ
            }
            if (!strtab || strsz == 0 || strsz > (64u << 20)) return out;
            // The string table's file offset, from the PT_LOAD segment that
            // holds its address.
            std::optional<std::uint64_t> off;
            for (const auto& l : segments_) {
                if (l.type == 1 && *strtab >= l.vaddr && *strtab - l.vaddr < l.filesz) off = l.offset + (*strtab - l.vaddr);
            }
            if (!off) return out;
            std::string strings(static_cast<std::size_t>(strsz), '\0');
            if (!read(strings.data(), strsz, *off)) return out;
            for (auto n : needed) {
                if (n >= strings.size()) continue;
                std::string name(strings.c_str() + n);
                if (!name.empty()) out.push_back(std::move(name));
            }
            return out;
        }
        return out;
    }

private:
    struct Segment {
        std::uint32_t type = 0;
        std::uint64_t offset = 0, vaddr = 0, filesz = 0;
    };
    ptr<os::File> f_;
    bool ok_ = false, is64_ = false;
    std::vector<Segment> segments_;

    // Reads n bytes at off into p; false on an error or a short file.
    bool read(void* p, std::uint64_t n, std::uint64_t off) {
        return f_ && !f_->ReadAt(std::span<byte>(static_cast<byte*>(p), static_cast<std::size_t>(n)), static_cast<int64>(off)).second;
    }
    static std::uint64_t u16(const unsigned char* p) { return std::uint64_t(p[0]) | std::uint64_t(p[1]) << 8; }
    static std::uint64_t u32(const unsigned char* p) { return u16(p) | u16(p + 2) << 16; }
    static std::uint64_t u64(const unsigned char* p) { return u32(p) | u32(p + 4) << 32; }
};

// The PT_INTERP of an ELF executable: the dynamic loader it names.
std::optional<std::string> interpreterOf(const std::string& exe) { return ElfReader(exe).Interpreter(); }

}  // namespace

std::vector<std::string> HomebrewData(const std::string& exe, const std::string& entry) {
    const std::string bin = filepath::Dir(exe).str(), prefix = filepath::Dir(bin).str();
    if (filepath::Base(bin).view() != "bin") return {};
    auto [real, rerr] = filepath::EvalSymlinks(exe);
    auto [realPrefix, perr] = filepath::EvalSymlinks(prefix);
    if (rerr || perr || !real.view().starts_with(realPrefix.str() + "/Cellar/")) return {};
    const std::string named = filepath::Join(bin, entry).str(), last = filepath::Base(named).str(), parent = filepath::Dir(named).str();
    if (!named.starts_with(prefix + "/share/")) return {};
    std::vector<std::string> out;
    auto [list, lerr] = gopp::os::ReadDir(parent);
    for (const auto& e : list) {
        if (!dsl::GlobMatch(last, e->Name().str())) continue;
        const std::string dir = filepath::Join(parent, e->Name()).str();
        if (auto [info, err] = gopp::os::Stat(dir); err || !info->IsDir()) continue;
        out.push_back(dir);
        // A directory that several packages share holds links to their files.
        auto [files, ferr] = gopp::os::ReadDir(dir);
        for (const auto& f : files) {
            const std::string link = filepath::Join(dir, f->Name()).str();
            if (auto [target, err] = gopp::os::Readlink(link); err) continue;
            if (auto [info, err] = gopp::os::Stat(link); !err) out.push_back(link);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::variant<std::string, std::string> BehindStandIn(const std::string& exe) {
    using R = std::variant<std::string, std::string>;
#if defined(__APPLE__)
    if (IsAppleStandIn(exe)) {
        const std::string name = filepath::Base(util::WeaklyCanonical(exe)).str();
        OutputOptions quiet;
        quiet.with_stderr = false;
        auto out = Output({"/usr/bin/xcrun", "-f", name}, quiet);
        std::string tool = out ? out->substr(0, out->find('\n')) : std::string();
        if (!tool.starts_with('/') || !util::IsRegularFile(tool) || IsAppleStandIn(tool)) {
            return R(std::in_place_index<1>, std::format("{} is Apple's stand-in for a tool of Xcode, and xcrun finds no {}: it needs Xcode or its "
                                                         "Command Line Tools", exe, name));
        }
        return R(std::in_place_index<0>, std::move(tool));
    }
#endif
    return R(std::in_place_index<0>, exe);
}

std::optional<std::string> Interpreter(const std::string& exe) { return interpreterOf(exe); }

std::vector<std::string> SharedLibraries(const std::string& exe, const std::string& loader_of) {
#if defined(__APPLE__)
    (void)loader_of;  // dyld is every program's
    std::vector<std::string> out = MachOLibraries(exe);
    if (auto app = FrameworkProgram(exe)) {
        out.push_back(*app);
        for (auto& lib : MachOLibraries(*app)) {
            if (std::find(out.begin(), out.end(), lib) == out.end()) out.push_back(std::move(lib));
        }
    }
    return out;
#elif defined(_WIN32)
    // The DLLs beside it that it and they import, where Windows looks
    // first; the others are Windows' own, or found on PATH.
    (void)loader_of;
    std::vector<std::string> found;
    const std::string dir = paths::Dir(exe).str();
    std::vector<std::string> next = {exe};
    while (!next.empty()) {
        const std::string file = std::move(next.back());
        next.pop_back();
        for (const auto& name : ImportedDlls(file)) {
            const std::string dll = paths::Join(dir, name).str();
            auto [fi, err] = os::Stat(dll);
            if (err || !fi->Mode().IsRegular() || std::find(found.begin(), found.end(), dll) != found.end()) continue;
            found.push_back(dll);
            next.push_back(dll);
        }
    }
    return found;
#else
    auto interp = interpreterOf(loader_of.empty() ? exe : loader_of);
    if (!interp) return {};  // static, or not ELF: it needs none
    return SharedLibrariesWith(*interp, {}, exe);
#endif
}

std::vector<std::string> SharedLibrariesWith(const std::string& loader, const std::vector<std::string>& dirs, const std::string& exe) {
    std::vector<std::string> out;
    const std::string* interp = &loader;
    // The directories it searches first, as LD_LIBRARY_PATH's (DSL-034).
    std::vector<std::string> with;
    if (!dirs.empty()) {
        std::string path;
        for (const auto& d : dirs) path += (path.empty() ? "" : ":") + d;
        with = {"--library-path", path};
    }
    auto command = [&](bool list) {
        std::vector<std::string> argv{loader};
        argv.insert(argv.end(), with.begin(), with.end());
        if (list) argv.push_back("--list");
        argv.push_back(exe);
        return argv;
    };
    OutputOptions quiet;
    quiet.with_stderr = false;
    std::string failed;
    quiet.failed_output = &failed;
    auto text = Output(command(true), quiet);
    // A library it can't find fails the listing (SANDBOX-001 rule 19):
    // musl's loader has listed what it found; glibc's lists nothing with
    // --list, but does, with "not found" for the rest, in the trace mode
    // that ldd uses, LD_TRACE_LOADED_OBJECTS, which only a glibc loader
    // knows (another would run the program).
    if (!text && !failed.empty()) text = failed;
    if (!text) {
        const std::string name = interp->substr(interp->rfind('/') + 1);
        const bool glibc = name.starts_with("ld-linux") || name.starts_with("ld64.so.") || name == "ld.so.1";
        if (!glibc) return {};
        OutputOptions trace = quiet;
        trace.failed_output = nullptr;
        trace.env.emplace_back("LD_TRACE_LOADED_OBJECTS", "1");
        text = Output(command(false), trace);
        if (!text) return {};
    }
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

std::vector<std::string> NeededLibraries(const std::string& file) { return ElfReader(file).Needed(); }

std::vector<std::string> ImportedDlls(const std::string& file) {
    std::vector<std::string> out;
    auto [f, err] = os::Open(file);
    if (err) return out;
    struct Close {
        ptr<os::File> f;
        ~Close() { (void)f->Close(); }
    } close{f};
    // The n bytes at off; empty on an error or past the file's end.
    auto read = [&](std::uint64_t off, std::size_t n) {
        std::vector<unsigned char> b(n);
        if (f->ReadAt(std::span<byte>(reinterpret_cast<byte*>(b.data()), n), static_cast<int64>(off)).second) b.clear();
        return b;
    };
    auto u16 = [](const std::vector<unsigned char>& b, std::size_t at) { return static_cast<std::uint32_t>(b[at] | b[at + 1] << 8); };
    auto u32 = [&](const std::vector<unsigned char>& b, std::size_t at) { return u16(b, at) | u16(b, at + 2) << 16; };
    const auto dos = read(0, 64);
    if (dos.empty() || dos[0] != 'M' || dos[1] != 'Z') return out;
    // The signature and the COFF header, the optional header, whose data
    // directory 1 is the import table, and the section table.
    const std::uint64_t pe = u32(dos, 0x3c);
    const auto coff = read(pe, 24);
    if (coff.empty() || std::memcmp(coff.data(), "PE\0\0", 4) != 0) return out;
    const std::uint32_t sections = u16(coff, 6), optional = u16(coff, 20);
    const auto opt = read(pe + 24, optional);
    if (opt.size() < 2) return out;
    const std::size_t dirs = u16(opt, 0) == 0x20b ? 112 : 96;  // PE32+, PE32
    if (opt.size() < dirs + 16) return out;
    const std::uint32_t imports = u32(opt, dirs + 8);
    if (imports == 0) return out;
    const auto table = read(pe + 24 + optional, std::size_t(sections) * 40);
    if (table.empty()) return out;
    // The place in the file of an address, from the section that has it.
    auto offsetOf = [&](std::uint32_t rva) -> std::optional<std::uint64_t> {
        for (std::size_t at = 0; at < table.size(); at += 40) {
            const std::uint32_t va = u32(table, at + 12), size = u32(table, at + 16);
            if (rva >= va && rva - va < size) return std::uint64_t(u32(table, at + 20)) + (rva - va);
        }
        return std::nullopt;
    };
    const auto first = offsetOf(imports);
    if (!first) return out;
    for (std::uint64_t k = 0; k < 4096; ++k) {  // ends with an empty descriptor
        const auto d = read(*first + k * 20, 20);
        if (d.empty() || u32(d, 12) == 0) break;
        const auto at = offsetOf(u32(d, 12));
        if (!at) break;
        std::string name;
        while (name.size() < 260) {
            const auto c = read(*at + name.size(), 1);
            if (c.empty() || c[0] == 0) break;
            name += static_cast<char>(c[0]);
        }
        if (!name.empty()) out.push_back(std::move(name));
    }
    return out;
}

std::vector<std::string> RunPath(const std::string& file) {
    ElfReader elf(file);
    auto paths = elf.Strings(29);                // DT_RUNPATH
    if (paths.empty()) paths = elf.Strings(15);  // DT_RPATH
    std::vector<std::string> out;
    for (const auto& p : paths) {
        for (std::size_t k = 0; k <= p.size();) {
            std::size_t end = std::min(p.find(':', k), p.size());
            if (end > k) out.push_back(p.substr(k, end - k));
            k = end + 1;
        }
    }
    return out;
}

std::optional<std::string> Soname(const std::string& file) { return ElfReader(file).Soname(); }

}  // namespace jolt::ident
