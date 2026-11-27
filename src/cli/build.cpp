#include "cli/build.hpp"

#include "engine/session.hpp"

#include <gopp/fmt.hpp>

namespace jolt::cli {

using namespace gopp;

int Build(std::span<const std::string> args, const std::filesystem::path& cwd, io::Writer& out, io::Writer& err) {
    engine::SessionOptions opts;
    opts.cwd = cwd;
    for (const auto& a : args) {
        if (a == "--keep-going") {
            opts.keep_going = true;
        } else if (a.starts_with("-")) {
            fmt::Println(err, "jolt build: unknown option {}", a);
            return 2;
        } else {
            opts.requests.push_back(a);
        }
    }
    opts.print = [&out](const std::string& text) { fmt::Print(out, "{}", text); };
    engine::SessionResult r = engine::RunSession(opts);
    for (const auto& n : r.notes) fmt::Println(err, "{}", n);
    for (const auto& e : r.errors) fmt::Println(err, "{}", e);
    if (r.exit_code == 2) return 2;
    if (r.exit_code != 0) {
        fmt::Println(err, "build failed: {} succeeded, {} failed, {} cancelled", r.report.succeeded_jobs, r.report.failed_jobs,
                     r.report.cancelled_jobs);
        return r.exit_code;
    }
    return 0;
}

}  // namespace jolt::cli
