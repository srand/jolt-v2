#include "cli/fmt.hpp"

#include "dsl/format.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>

#include <vector>

namespace jolt::cli {

using namespace gopp;

int Fmt(std::span<const std::string> args, io::Writer& out, io::Writer& err) {
    bool check = false;
    std::vector<std::string> paths;
    for (const auto& a : args) {
        if (a == "--check") {
            check = true;
        } else if (a.starts_with("-")) {
            fmt::Println(err, "jolt fmt: unknown option {}", a);
            return 2;
        } else {
            paths.push_back(a);
        }
    }
    if (paths.empty()) {
        // Formatting the whole workspace needs recipe discovery (ENGINE-001).
        fmt::Println(err, "jolt fmt: name the files to format; formatting the whole workspace isn't implemented yet");
        return 2;
    }
    int code = 0;
    for (const auto& path : paths) {
        auto [data, rerr] = os::ReadFile(path);
        if (rerr) {
            fmt::Println(err, "{}: {}", path, rerr.Error().view());
            code = 1;
            continue;
        }
        dsl::SourceFile src{path, std::string(asStringView(data)), dsl::KindOf(path)};
        auto res = dsl::Format(src);
        if (auto* e = std::get_if<dsl::SyntaxError>(&res)) {
            fmt::Println(err, "{}", e->String());
            code = 1;
            continue;
        }
        const std::string& formatted = std::get<std::string>(res);
        if (formatted == src.text) continue;
        if (check) {
            fmt::Println(out, "{}", path);
            code = 1;
            continue;
        }
        auto [info, serr] = os::Stat(path);
        auto mode = serr ? fs::FileMode(0644) : info->Mode().Perm();
        if (auto werr = os::WriteFile(path, std::string_view(formatted), mode)) {
            fmt::Println(err, "{}: {}", path, werr.Error().view());
            code = 1;
        }
    }
    return code;
}

}  // namespace jolt::cli
