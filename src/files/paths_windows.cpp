// Jolt's paths on Windows (paths.hpp, DSL-002 rule 10): go++'s filepath
// with Windows' rules, every path returned with / between its parts.
#if defined(_WIN32)
#include "files/paths.hpp"

#include <algorithm>

namespace jolt::paths {

namespace filepath = gopp::filepath;

gopp::string FromOS(std::string_view p) {
    std::string s(p);
    std::replace(s.begin(), s.end(), '\\', '/');
    return gopp::string(s);
}

gopp::string ToOS(std::string_view p) {
    std::string s(p);
    std::replace(s.begin(), s.end(), '/', '\\');
    return gopp::string(s);
}

gopp::string Clean(std::string_view p) { return FromOS(filepath::Clean(p)); }

std::pair<gopp::string, gopp::string> Split(std::string_view p) {
    auto [dir, file] = filepath::Split(p);
    return {FromOS(dir), file};
}

gopp::string Join(std::span<const std::string_view> elem) { return FromOS(filepath::Join(elem)); }

gopp::string Ext(std::string_view p) { return filepath::Ext(p); }

gopp::string Base(std::string_view p) { return FromOS(filepath::Base(p)); }

gopp::string Dir(std::string_view p) { return FromOS(filepath::Dir(p)); }

bool IsAbs(std::string_view p) { return filepath::IsAbs(p); }

gopp::string VolumeName(std::string_view p) { return FromOS(filepath::VolumeName(p)); }

// path::Match, as on Linux: '/' separates, '\' escapes. Jolt's paths have
// no '\' between their parts.
std::pair<bool, gopp::error> Match(std::string_view pattern, std::string_view name) { return gopp::path::Match(pattern, name); }

std::pair<std::vector<gopp::string>, gopp::error> Glob(std::string_view pattern) {
    auto [m, err] = filepath::Glob(ToOS(pattern));
    for (auto& s : m) s = FromOS(s);
    return {std::move(m), err};
}

std::pair<gopp::string, gopp::error> Abs(std::string_view p) {
    auto [a, err] = filepath::Abs(p);
    return {FromOS(a), err};
}

std::pair<gopp::string, gopp::error> Rel(std::string_view basepath, std::string_view targpath) {
    auto [r, err] = filepath::Rel(basepath, targpath);
    return {FromOS(r), err};
}

std::pair<gopp::string, gopp::error> EvalSymlinks(std::string_view p) {
    auto [r, err] = filepath::EvalSymlinks(p);
    return {FromOS(r), err};
}

gopp::error WalkDir(std::string_view root, const gopp::fs::WalkDirFunc& fn) {
    return filepath::WalkDir(root, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        const gopp::string s = FromOS(p);
        return fn(std::string_view(s), d, err);
    });
}

}  // namespace jolt::paths
#endif
