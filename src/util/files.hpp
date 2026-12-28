// Small functions on files that several areas need, over go++'s os.
#pragma once

#include <gopp/errors.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace jolt::util {

// A file's content; nullopt if it can't be read.
std::optional<std::string> ReadFile(const std::string& path);

// Writes data to a file of mode 0644, creating its directory; or the error,
// which names the file.
std::optional<std::string> WriteFileBelow(const std::string& path, std::string_view data);

// Copies a file's content, and its mode whatever the umask. With overwrite,
// a file at to is replaced; without, it is an error. (Not CopyFile,
// which windows.h defines as a macro.)
gopp::error CopyFileTo(const std::string& from, const std::string& to, bool overwrite);

// What a path names, links followed.
bool Exists(const std::string& path);
bool IsRegularFile(const std::string& path);
bool IsDirectory(const std::string& path);

// path made absolute, with the links of its part that exists followed. The
// first reports what kept it from following them, other than that a part of
// the path doesn't exist, with path as it was; the second goes on with what
// it can follow.
std::pair<std::string, gopp::error> WeaklyCanonicalOrError(const std::string& path);
std::string WeaklyCanonical(const std::string& path);

// path cleaned, with the "/" at its end kept: it says that it names a
// directory.
std::string CleanKeepingSlash(std::string_view path);

}  // namespace jolt::util
