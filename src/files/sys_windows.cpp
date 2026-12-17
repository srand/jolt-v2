// files/sys.hpp on Windows: Stat and Lstat from go++'s os::Stat and
// os::Lstat (docs/windows-port.md). Linux's builds compile this file to
// nothing.
#if defined(_WIN32)

#include "files/sys.hpp"

namespace jolt::files {

namespace {

gopp::error fill(const gopp::ptr<gopp::os::FileInfo>& fi, Stat_t* st) {
    const gopp::os::FileMode m = fi->Mode();
    gopp::uint32 type = gopp::syscall::S_IFREG_;
    if (m.IsDir()) type = gopp::syscall::S_IFDIR_;
    else if (m & gopp::os::ModeSymlink) type = gopp::syscall::S_IFLNK_;
    else if (m & gopp::os::ModeNamedPipe) type = gopp::syscall::S_IFIFO_;
    else if (m & gopp::os::ModeCharDevice) type = gopp::syscall::S_IFCHR_;
    *st = Stat_t{};
    st->Mode = type | static_cast<gopp::uint32>(m.Perm());
    st->Size = fi->Size();
    const gopp::int64 ns = fi->ModTime().UnixNano();
    st->Mtim = gopp::syscall::Timespec{ns / 1000000000, ns % 1000000000};
    st->Ctim = st->Mtim;
    return nullptr;
}

}  // namespace

gopp::error Stat(std::string_view path, Stat_t* st) {
    auto [fi, err] = gopp::os::Stat(path);
    if (err) return err;
    return fill(fi, st);
}

gopp::error Fstat(gopp::os::File& f, Stat_t* st) {
    auto [fi, err] = f.Stat();
    if (err) return err;
    if (auto ferr = fill(fi, st)) return ferr;
    // The file's index on its volume, as Go's os.SameFile compares it.
    gopp::syscall::ByHandleFileInformation d;
    if (gopp::syscall::GetFileInformationByHandle(f.Fd(), &d)) return nullptr;
    st->Ino = (static_cast<gopp::uint64>(d.FileIndexHigh) << 32) | d.FileIndexLow;
    return nullptr;
}

gopp::error Lstat(std::string_view path, Stat_t* st) {
    auto [fi, err] = gopp::os::Lstat(path);
    if (err) return err;
    return fill(fi, st);
}

}  // namespace jolt::files

#endif  // _WIN32
