// The binfmt_misc registrations of the machine (SANDBOX-010), read from
// the files of /proc/sys/fs/binfmt_misc as the kernel writes them, on
// go++ only (ADR-0021).
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <charconv>

namespace jolt::sandbox {

using namespace gopp;

namespace {

std::string readText(const std::string& path) {
    auto [data, err] = os::ReadFile(path);
    if (err) return {};
    return std::string(asStringView(data));
}

// The bytes of hex, two digits each; nothing if it isn't hexadecimal.
std::optional<std::string> hexBytes(std::string_view hex) {
    if (hex.size() % 2) return std::nullopt;
    std::string out;
    for (std::size_t k = 0; k < hex.size(); k += 2) {
        unsigned v = 0;
        auto [p, ec] = std::from_chars(hex.data() + k, hex.data() + k + 2, v, 16);
        if (ec != std::errc() || p != hex.data() + k + 2) return std::nullopt;
        out += static_cast<char>(v);
    }
    return out;
}

}  // namespace

std::vector<Emulator> Emulators(const std::string& dir) {
    std::vector<Emulator> out;
    if (readText(filepath::Join(dir, "status").str()).starts_with("disabled")) return out;
    auto [entries, err] = os::ReadDir(dir);
    if (err) return out;
    for (const auto& entry : entries) {
        const std::string name = entry->Name().str();
        if (name == "register" || name == "status") continue;
        // enabled, interpreter <path>, flags: <letters>, and offset, magic
        // and mask, or extension .<ext> (fs/binfmt_misc.c's entry_status).
        Emulator e;
        e.name = name;
        bool enabled = false, ok = true;
        const std::string text = readText(filepath::Join(dir, name).str());
        for (std::size_t at = 0; at < text.size();) {
            std::size_t nl = text.find('\n', at);
            if (nl == std::string::npos) nl = text.size();
            const std::string_view line = std::string_view(text).substr(at, nl - at);
            at = nl + 1;
            if (line == "enabled") {
                enabled = true;
            } else if (line.starts_with("interpreter ")) {
                e.interpreter = line.substr(12);
            } else if (line.starts_with("flags:")) {
                e.fixed = line.find('F', 6) != std::string_view::npos;
            } else if (line.starts_with("offset ")) {
                auto v = line.substr(7);
                auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), e.offset);
                ok = ok && ec == std::errc() && e.offset >= 0;
            } else if (line.starts_with("magic ")) {
                auto b = hexBytes(line.substr(6));
                ok = ok && b.has_value();
                if (b) e.magic = *b;
            } else if (line.starts_with("mask ")) {
                auto b = hexBytes(line.substr(5));
                ok = ok && b.has_value();
                if (b) e.mask = *b;
            } else if (line.starts_with("extension .")) {
                e.extension = line.substr(11);
            }
        }
        if (!enabled || !ok || e.interpreter.empty() || (e.magic.empty() && e.extension.empty())) continue;
        out.push_back(std::move(e));
    }
    return out;
}

bool Runs(const Emulator& e, std::string_view name, std::string_view head) {
    if (!e.extension.empty()) {
        const std::size_t dot = name.rfind('.');
        return dot != std::string_view::npos && name.substr(dot + 1) == e.extension;
    }
    if (e.magic.empty() || e.offset < 0 || head.size() < static_cast<std::size_t>(e.offset) + e.magic.size()) return false;
    for (std::size_t k = 0; k < e.magic.size(); ++k) {
        const unsigned char m = k < e.mask.size() ? static_cast<unsigned char>(e.mask[k]) : 0xff;
        const unsigned char b = static_cast<unsigned char>(head[static_cast<std::size_t>(e.offset) + k]);
        if ((b & m) != (static_cast<unsigned char>(e.magic[k]) & m)) return false;
    }
    return true;
}

}  // namespace jolt::sandbox
