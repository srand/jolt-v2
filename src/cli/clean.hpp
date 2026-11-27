// jolt clean (ENGINE-012): remove build results, of some task instances or
// all of them.
#pragma once

#include <gopp/io.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace jolt::cli {

struct CleanOptions {
    std::vector<std::string> requests;  // none: everything
    bool yes = false;                   // --yes: don't ask
    std::filesystem::path cache_dir;    // the local cache; its default location if empty
    bool terminal = false;              // whether stdin is a terminal, to ask on
    std::function<bool()> confirm;      // asks the user; for tests
};

int Clean(const CleanOptions& opts, const std::filesystem::path& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
