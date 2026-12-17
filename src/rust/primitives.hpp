// The primitives of the Rust rules rule.rust.executable and rule.rust.test
// (RUST-001, RUST-002): rust.build, rust.test, rust.list and rust.report;
// rust.crates, which Jolt runs itself, is in crates.hpp (RUST-003).
//
// rust.build, rust.test and rust.list run the configuration's rust
// toolchain in the job's sandbox through Jolt's Rust helper: this
// executable, at HelperPath, which answers under that name (ProgramMain).
// The helper sets cargo's environment from its options (CARGO_HOME with the
// crates as a source replacement for crates.io, CARGO_TARGET_DIR, the
// linker, RUSTFLAGS, with cc the C/C++ toolchain's CC, CXX and AR), runs
// cargo, and writes what Jolt reads back: a rust.build job's binary, a
// rust.test job's JUnit XML report, and a rust.list job's listing of the
// workspace's packages, from which Jolt creates one rust.test job per
// package with tests (ADR-0004).
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::rust {

// rust.crates, rust.build, rust.test, rust.list or rust.report.
bool IsPrimitive(const std::string& kind);

// Whether a job of the kind runs cargo: rust.build, rust.test and rust.list.
bool RunsCargo(const std::string& kind);

// Whether a job runs cargo with cc (its field cc).
bool UsesCc(const dsl::DeclaredJob& job);

// The fields of a kind of IsPrimitive.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The Rust target triple of an os and arch of a configuration (RUST-001
// rule 1), or nothing for one that has none.
std::optional<std::string> DefaultTarget(const std::string& os, const std::string& arch);

// The command of a job of the kind (not rust.crates). The workspace's
// Cargo.toml files are read to find its packages, whose files are the
// job's inputs, and a rust.build job's binary (RUST-001).
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// Where the helper is in a job's sandbox, and the placeholders of cargo,
// rustc and the helper in its command.
inline constexpr const char* HelperPath = "/jolt/rust/bin/jolt-rust";
inline constexpr const char* CargoPlaceholder = "rust.cargo";
inline constexpr const char* RustcPlaceholder = "rust.rustc";
inline constexpr const char* HelperPlaceholder = "rust.helper";
// The rust toolchain's llvm-profdata and llvm-cov, the llvm-tools component
// in lib/rustlib/<host triple>/bin of its sysroot, which a rust.test job of
// a coverage configuration converts its profiles with (COVERAGE-001 rule 6).
inline constexpr const char* LlvmProfdataPlaceholder = "rust.llvm_profdata";
inline constexpr const char* LlvmCovPlaceholder = "rust.llvm_cov";

// The listing a rust.list job writes: each package of the workspace, by
// name, workspace directory ("." for the root) and whether it has tests,
// and the directories of the workspace packages it depends on, directly
// or not.
struct ListedPackage {
    std::string name;
    std::string dir;
    bool tests = false;
    std::vector<std::string> deps;
};
std::string EncodeListing(const std::vector<ListedPackage>& packages);
std::variant<std::vector<ListedPackage>, std::string> DecodeListing(const std::string& text);

// The rust.test jobs a rust.list job creates from its listing: one per
// package with tests, named by the package (RUST-002). Each reads the
// files of its package and of the packages it depends on, every
// Cargo.toml and Cargo.lock as declared inputs, and the other files of
// the workspace as candidates, which count by their paths only: cargo
// needs them to load the workspace, but doesn't read them. Their ids
// follow the list job's.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing);

// Why a rust.build, rust.list or rust.test job whose cargo exited with
// exit_code failed: for rust.test the packages and failed tests its report
// names (RUST-002).
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report);

// The helper's main, when this executable is started as jolt-rust;
// nothing otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::rust
