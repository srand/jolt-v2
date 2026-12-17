// jolt clean (ENGINE-012): remove build results, of some task instances or
// all of them.
#pragma once

#include <gopp/io.hpp>

#include <functional>
#include <string>
#include <vector>

namespace jolt::cli {

struct CleanOptions {
    std::vector<std::string> requests;  // none: everything
    // -d, --default <task>:<param>=<value>[,...] (DSL-004): each option as
    // given, as "-d lib:debug=true", and its argument.
    std::vector<std::pair<std::string, std::string>> defaults;
    bool yes = false;                   // --yes: don't ask
    std::string cache_dir;              // the local cache; its default location if empty
    bool terminal = false;              // whether stdin is a terminal, to ask on
    std::function<bool()> confirm;      // asks the user; for tests
};

int Clean(const CleanOptions& opts, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
