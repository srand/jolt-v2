#include "util/files.hpp"

#include "files/paths.hpp"

#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <format>

namespace jolt::util {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

std::optional<std::string> ReadFile(const std::string& path) {
    auto [data, err] = os::ReadFile(path);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

std::optional<std::string> WriteFileBelow(const std::string& path, std::string_view data) {
    os::MkdirAll(filepath::Dir(path).str(), 0777);
    if (auto err = os::WriteFile(path, gopp::as_bytes(data), 0644)) return std::format("{}: {}", path, err.Error().str());
    return std::nullopt;
}

gopp::error CopyFileTo(const std::string& from, const std::string& to, bool overwrite) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) {
        in->Close();
        return serr;
    }
    const os::FileMode mode = fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky);
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | (overwrite ? os::O_TRUNC_ : os::O_EXCL_), mode);
    if (oerr) {
        in->Close();
        return oerr;
    }
    auto [n, cerr] = gopp::io::Copy(*out, *in);
    in->Close();
    if (!cerr) cerr = out->Chmod(mode);
    if (auto e = out->Close(); !cerr) cerr = e;
    return cerr;
}

bool Exists(const std::string& path) { return !os::Stat(path).second; }

bool IsRegularFile(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->Mode().IsRegular();
}

bool IsDirectory(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->IsDir();
}

namespace {

std::pair<std::string, gopp::error> weaklyCanonical(const std::string& path, bool report) {
    auto [abs, err] = filepath::Abs(path);
    if (err) return {path, err};
    std::string head = abs.str(), tail;
    for (;;) {
        auto [real, rerr] = filepath::EvalSymlinks(head);
        if (!rerr) return {tail.empty() ? real.str() : filepath::Join(real, tail).str(), nullptr};
        if (report && !gopp::errors::Is(rerr, gopp::syscall::ENOENT_) && !gopp::errors::Is(rerr, gopp::syscall::ENOTDIR_)) return {path, rerr};
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return {abs.str(), nullptr};
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = std::move(parent);
    }
}

}  // namespace

std::pair<std::string, gopp::error> WeaklyCanonicalOrError(const std::string& path) { return weaklyCanonical(path, true); }

std::string WeaklyCanonical(const std::string& path) { return weaklyCanonical(path, false).first; }

std::string CleanKeepingSlash(std::string_view path) {
    if (path.empty()) return {};
    std::string s = filepath::Clean(path).str();
    const bool trailing = path.ends_with('/') || path.ends_with("/.") || (path.ends_with("/..") && !s.ends_with(".."));
    if (trailing && s != "/" && s != ".") s += '/';
    return s;
}

}  // namespace jolt::util
