// A fake Windows machine with msvc installations for the search with
// vswhere (CXX-009): a %ProgramFiles(x86)% whose vswhere.exe, and the
// installations' cl.exe, lib.exe and link.exe, are the test program
// (sandbox/helper.hpp), and a Windows Kits root with Windows SDKs.
#pragma once

#include "ident/msvc.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <string>
#include <vector>

namespace jolt::testing {

class FakeMsvc {
public:
    explicit FakeMsvc(std::string root) : root_(std::move(root)) {
        MkdirAll(root_);
        program_files_x86_ = Join(root_, "Program Files (x86)");
        kits_ = Join(root_, "Windows Kits", "10");
    }

    std::string Root() const { return root_; }
    std::string ProgramFilesX86() const { return program_files_x86_; }
    std::string Kits() const { return kits_; }
    std::string Vswhere() const { return Join(program_files_x86_, "Microsoft Visual Studio", "Installer", "vswhere.exe"); }

    // The machine, as the search reads it: amd64, with vswhere.exe if
    // InstallVswhere was called, and the Kits root.
    ident::MsvcMachine Machine() const {
        ident::MsvcMachine m;
        m.program_files_x86 = program_files_x86_;
        m.kits_root = kits_;
        m.host_arch = "amd64";
        return m;
    }

    // vswhere.exe, listing the installations added so far and those added
    // later.
    void InstallVswhere() {
        MkdirAll(Dir(Vswhere()));
        place(Vswhere());
        writeList();
    }

    // An installation at <root>/<name> whose default MSVC tools are of
    // tools_version, whose cl.exe reports cl_version, with the tools of
    // Hostx64\<target> for each of targets (x64, x86, arm64). Returns its
    // path.
    std::string Install(const std::string& name, const std::string& tools_version, const std::string& cl_version,
                        const std::vector<std::string>& targets = {"x64"}) {
        const std::string inst = Join(root_, name);
        installations_.push_back(inst);
        WriteFile(Join(inst, "VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt"), tools_version + "\r\n");
        const std::string tools = Join(inst, "VC/Tools/MSVC", tools_version);
        WriteFile(Join(tools, "include/vcruntime.h"), "// " + tools_version + "\n");
        for (const auto& t : targets) {
            WriteFile(Join(tools, "lib", t, "msvcrt.lib"), "msvcrt " + t + "\n");
            const std::string bin = Join(tools, "bin/Hostx64", t);
            MkdirAll(bin);
            for (const char* p : {"cl.exe", "lib.exe", "link.exe"}) place(Join(bin, p));
            WriteFile(Join(bin, "c1xx.dll"), "c1xx " + cl_version + " " + t + "\n");
            WriteFile(Join(bin, "cl.version"), cl_version + "\n");
        }
        writeList();
        return inst;
    }

    // A Windows SDK of version in the Kits root, with windows.h unless
    // without_windows_h, and the include directories dirs.
    void Sdk(const std::string& version, bool without_windows_h = false,
             const std::vector<std::string>& dirs = {"ucrt", "um", "shared", "winrt", "cppwinrt"}) {
        for (const auto& d : dirs) WriteFile(Join(kits_, "Include", version, d, d + ".h"), "// " + version + "\n");
        if (!without_windows_h) WriteFile(Join(kits_, "Include", version, "um/windows.h"), "// windows.h " + version + "\n");
        for (const char* t : {"x64", "x86", "arm64"}) {
            WriteFile(Join(kits_, "Lib", version, "ucrt", t, "ucrt.lib"), std::string("ucrt ") + t + "\n");
            WriteFile(Join(kits_, "Lib", version, "um", t, "kernel32.lib"), std::string("kernel32 ") + t + "\n");
        }
    }

    // What vswhere.exe was last run with.
    std::string VswhereArgs() const { return ReadFile(Join(Dir(Vswhere()), "vswhere.args")); }

private:
    std::string root_, program_files_x86_, kits_;
    std::vector<std::string> installations_;

    // The test program at path: a symbolic link on Linux and macOS; on
    // Windows, whose symbolic links need a privilege, a hard link, or a
    // copy where there can be none (the test program is over a GB, and a
    // fake machine has several of them).
    static void place(const std::string& path) {
        Remove(path);
#if defined(_WIN32)
        if (gopp::os::Link(HelperProgram(), path)) CopyFile(HelperProgram(), path);
#else
        Symlink(HelperProgram(), path);
#endif
    }

    void writeList() {
        if (!IsRegular(Vswhere())) return;
        std::string json = "[";
        for (std::size_t k = 0; k < installations_.size(); ++k) {
            // As vswhere writes it: Windows's path, its \ escaped.
            std::string p;
            for (char c : installations_[k]) p += c == '/' ? std::string("\\\\") : std::string(1, c);
            json += std::string(k ? "," : "") + "\n  {\n    \"instanceId\": \"" + std::to_string(k) + "\",\n    \"installationPath\": \"" + p + "\"\n  }";
        }
        WriteFile(Join(Dir(Vswhere()), "vswhere.json"), json + "\n]\n");
    }
};

}  // namespace jolt::testing
