#include "cxx/modules.hpp"

#include <gopp/encoding/json.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <functional>
#include <map>
#include <set>

namespace jolt::cxx::modules {

namespace json = gopp::json;

std::variant<ScanResult, std::string> ParseP1689(std::string_view text) {
    json::Value v;
    if (auto err = json::Unmarshal(text, &v)) return std::format("it isn't JSON: {}", std::string(err.Error()));
    if (!v.IsObject() || !v["rules"].IsArray()) return std::string("it has no rules");
    // One rule per scanned source; a scan of one source has one.
    const auto& rules = v["rules"].AsArray();
    if (rules.size() != 1 || !rules[0].IsObject()) return std::format("it has {} rules instead of one", rules.size());
    const json::Value& rule = rules[0];
    ScanResult r;
    if (const json::Value& provides = rule["provides"]; !provides.IsNull()) {
        if (!provides.IsArray()) return std::string("its provides isn't a list");
        if (provides.size() > 1) return std::format("it provides {} modules", provides.size());
        for (const auto& p : provides.AsArray()) {
            if (!p["logical-name"].IsString()) return std::string("a module it provides has no logical-name");
            r.provides = std::string(p["logical-name"].AsString());
            r.interface = p["is-interface"].IsBool() ? p["is-interface"].AsBool() : true;
        }
    }
    if (const json::Value& requires_ = rule["requires"]; !requires_.IsNull()) {
        if (!requires_.IsArray()) return std::string("its requires isn't a list");
        for (const auto& q : requires_.AsArray()) {
            if (!q["logical-name"].IsString()) return std::string("a module it requires has no logical-name");
            Import i;
            i.name = std::string(q["logical-name"].AsString());
            std::string method = q["lookup-method"].IsString() ? std::string(q["lookup-method"].AsString()) : std::string("by-name");
            i.header_unit = method == "include-angle" || method == "include-quote" || i.name.starts_with("<") || i.name.starts_with("\"") ||
                            i.name.starts_with("/") || i.name.starts_with("./");
            if (method == "include-angle" && !i.name.starts_with("<")) i.name = "<" + i.name + ">";
            if (method == "include-quote" && !i.name.starts_with("\"")) i.name = "\"" + i.name + "\"";
            r.imports.push_back(std::move(i));
        }
    }
    return r;
}

std::optional<std::string> UnsupportedImport(const ScanResult& r) {
    for (const auto& i : r.imports) {
        if (i.header_unit || i.name == "std" || i.name == "std.compat") return i.name;
    }
    return std::nullopt;
}

std::optional<std::string> HeaderUnitImport(std::string_view text) {
    std::size_t k = 0;
    auto spaces = [&] {
        while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) ++k;
    };
    auto word = [&](std::string_view w) {
        if (text.substr(k, w.size()) != w) return false;
        std::size_t after = k + w.size();
        if (after < text.size() && (std::isalnum(static_cast<unsigned char>(text[after])) || text[after] == '_')) return false;
        k = after;
        return true;
    };
    // A line of [export] import <...>; or [export] import "...";
    for (std::size_t line = 0; line < text.size();) {
        std::size_t end = text.find('\n', line);
        if (end == std::string_view::npos) end = text.size();
        k = line;
        spaces();
        if (word("export")) spaces();
        if (word("import")) {
            spaces();
            if (k < text.size() && (text[k] == '<' || text[k] == '"')) {
                char close = text[k] == '<' ? '>' : '"';
                std::size_t c = text.find(close, k + 1);
                if (c != std::string_view::npos && c < end) return std::string(text.substr(k, c - k + 1));
            }
        }
        line = end + 1;
    }
    return std::nullopt;
}

std::string BmiName(const std::string& module, const std::string& toolchain) {
    std::string name = module;
    std::replace(name.begin(), name.end(), ':', '-');
    return name + (toolchain == "clang" ? ".pcm" : ".gcm");
}

std::variant<std::vector<Compile>, std::string> Resolve(const std::vector<Unit>& units) {
    auto named = [&](std::size_t u) { return std::format("\"{}\" of the task \"{}\"", units[u].source, units[u].task); };
    // Each module's provider; two are an error (CXX-006).
    std::map<std::string, std::size_t> provider;
    for (std::size_t u = 0; u < units.size(); ++u) {
        if (!units[u].scan.provides) continue;
        auto [it, added] = provider.emplace(*units[u].scan.provides, u);
        if (!added) {
            return std::format("the module \"{}\" is provided by two sources: {} and {}", *units[u].scan.provides, named(it->second), named(u));
        }
    }
    // The units each unit imports directly, where they are known.
    std::vector<std::vector<std::size_t>> direct(units.size());
    std::vector<Compile> out(units.size());
    for (std::size_t u = 0; u < units.size(); ++u) {
        for (const auto& i : units[u].scan.imports) {
            auto p = provider.find(i.name);
            if (p == provider.end()) {
                if (units[u].own && !out[u].error) {
                    out[u].error = std::format("{} imports the module \"{}\", which neither the task nor a dependency it sees provides", named(u), i.name);
                }
                continue;
            }
            if (std::find(direct[u].begin(), direct[u].end(), p->second) == direct[u].end()) direct[u].push_back(p->second);
            // A module of a dependency built with another C++ standard.
            const Unit& from = units[p->second];
            if (units[u].own && !from.own && from.std != units[u].std && !out[u].error) {
                out[u].error = std::format("{} imports the module \"{}\" of the dependency \"{}\", whose modules artifact has cxx.std = \"{}\", but \"{}\" "
                                           "is compiled with cxx.std = \"{}\"",
                                           named(u), i.name, from.task, from.std, units[u].source, units[u].std);
            }
        }
    }
    // An import cycle (ENGINE-INV-001): the modules and sources in it.
    std::vector<int> state(units.size(), 0);  // 0 unseen, 1 on the path, 2 done
    std::vector<std::size_t> path;
    std::optional<std::string> cycle;
    std::function<void(std::size_t)> visit = [&](std::size_t u) {
        state[u] = 1;
        path.push_back(u);
        for (std::size_t p : direct[u]) {
            if (cycle) return;
            if (state[p] == 1) {
                auto from = std::find(path.begin(), path.end(), p);
                std::string s;
                for (auto it = from; it != path.end(); ++it) {
                    const Unit& x = units[*it];
                    s += std::format("\"{}\" ({}) imports ", x.scan.provides.value_or(x.source), x.source);
                }
                s += std::format("\"{}\"", units[p].scan.provides.value_or(units[p].source));
                cycle = "an import cycle between modules: " + s;
                return;
            }
            if (state[p] == 0) visit(p);
        }
        path.pop_back();
        state[u] = 2;
    };
    for (std::size_t u = 0; u < units.size() && !cycle; ++u) {
        if (state[u] == 0) visit(u);
    }
    if (cycle) return *cycle;
    // Each own unit's imports, transitively, nearest first.
    for (std::size_t u = 0; u < units.size(); ++u) {
        if (!units[u].own) continue;
        std::vector<std::size_t> order;
        std::vector<std::size_t> queue = direct[u];
        for (std::size_t k = 0; k < queue.size(); ++k) {
            std::size_t p = queue[k];
            if (p == u || std::find(order.begin(), order.end(), p) != order.end()) continue;
            order.push_back(p);
            for (std::size_t q : direct[p]) queue.push_back(q);
        }
        out[u].imports = std::move(order);
    }
    return out;
}

}  // namespace jolt::cxx::modules
