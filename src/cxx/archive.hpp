// Static libraries without what differs from build to build (CXX-004 rule
// 13), where the toolchain's archiver can't leave it out: Apple's ar.
#pragma once

#include <optional>
#include <string>

namespace jolt::cxx {

// The headers of an archive's members with the date, the owner and the
// group 0 and the mode 100644, as ar's option D writes them. Content that
// isn't an archive, or is a damaged one, stays as it is. True if it changed.
bool SettleArchive(std::string& content);

// The same for the file at path. An error if it can't be read or written.
std::optional<std::string> SettleArchiveFile(const std::string& path);

}  // namespace jolt::cxx
