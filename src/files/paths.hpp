// Jolt's paths (DSL-002 rule 10): /-separated on every OS. On Windows too,
// the text of a path, the directories that placeholders stand for and the
// paths Jolt writes into a job's command, its environment and the files it
// writes for the job use / between their parts, after the drive letter
// where the path has one (C:/ws/a.txt). Jolt turns a path into the OS's own
// form only where it calls the OS itself, and the OS's paths it reads (the
// working directory, an absolute path, a resolved link, a directory
// walked) come back in Jolt's form. So evaluating a recipe gives the same
// result on every OS (DSL-003 rule 6).
//
// This namespace has the functions of go++'s filepath that Jolt uses, with
// the same names and contracts, for Jolt's paths:
//
//     namespace filepath = jolt::paths;   // Jolt's paths, not the OS's
//     filepath::Join(ws, "src", name);    // C:/ws/src/a.cpp on Windows
//
// On Linux, where the OS's paths are Jolt's, they are go++'s filepath
// itself, so that Linux's behavior and its cost stay as they were. On
// Windows they are filepath's with Windows' rules (a volume name, '\' and
// '/' both separators), with every path they return in Jolt's form.
//
// Code that is the OS's alone (the sandbox's, the Linux-only files) uses
// go++'s filepath directly.
#pragma once

#include <gopp/errors.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>
#include <gopp/path.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/string.hpp>

#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jolt::paths {

using gopp::filepath::SkipAll;
using gopp::filepath::SkipDir;

#if defined(_WIN32)

// p with each '\' replaced by '/': an OS path in Jolt's form.
gopp::string FromOS(std::string_view p);
// p with each '/' replaced by '\': Jolt's path in the OS's form, for the
// calls to the OS that need it (most accept '/').
gopp::string ToOS(std::string_view p);

inline gopp::string ToSlash(std::string_view p) { return FromOS(p); }
inline gopp::string FromSlash(std::string_view p) { return gopp::string(p); }

gopp::string Clean(std::string_view p);
std::pair<gopp::string, gopp::string> Split(std::string_view p);
gopp::string Join(std::span<const std::string_view> elem);
inline gopp::string Join(std::initializer_list<std::string_view> elem) {
    return Join(std::span<const std::string_view>(elem.begin(), elem.size()));
}
template <class... S>
gopp::string Join(const S&... elem) {
    return Join({std::string_view(elem)...});
}
gopp::string Ext(std::string_view p);
gopp::string Base(std::string_view p);
gopp::string Dir(std::string_view p);
bool IsAbs(std::string_view p);
gopp::string VolumeName(std::string_view p);
std::pair<bool, gopp::error> Match(std::string_view pattern, std::string_view name);
std::pair<std::vector<gopp::string>, gopp::error> Glob(std::string_view pattern);
std::pair<gopp::string, gopp::error> Abs(std::string_view p);
std::pair<gopp::string, gopp::error> Rel(std::string_view basepath, std::string_view targpath);
std::pair<gopp::string, gopp::error> EvalSymlinks(std::string_view p);
// filepath::WalkDir, the paths given to fn in Jolt's form.
gopp::error WalkDir(std::string_view root, const gopp::fs::WalkDirFunc& fn);

#else

inline gopp::string FromOS(std::string_view p) { return gopp::string(p); }
inline gopp::string ToOS(std::string_view p) { return gopp::string(p); }

using gopp::filepath::Abs;
using gopp::filepath::Base;
using gopp::filepath::Clean;
using gopp::filepath::Dir;
using gopp::filepath::EvalSymlinks;
using gopp::filepath::Ext;
using gopp::filepath::FromSlash;
using gopp::filepath::Glob;
using gopp::filepath::IsAbs;
using gopp::filepath::Join;
using gopp::filepath::Match;
using gopp::filepath::Rel;
using gopp::filepath::Split;
using gopp::filepath::ToSlash;
using gopp::filepath::VolumeName;
using gopp::filepath::WalkDir;

#endif

// The target of the symbolic link at p, in Jolt's form (a link's target is
// a path too: CACHE-004 keeps it /-separated); an error if p isn't a link.
inline std::pair<gopp::string, gopp::error> Readlink(std::string_view p) {
    auto [target, err] = gopp::os::Readlink(p);
    return {FromOS(target), err};
}

// The working directory, in Jolt's form; an error if it can't be read.
inline std::pair<gopp::string, gopp::error> Getwd() {
    auto [wd, err] = gopp::os::Getwd();
    return {FromOS(wd), err};
}

}  // namespace jolt::paths
