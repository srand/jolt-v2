// The primitive protobuf.generate of the builtin rules rule.protobuf.cxx,
// rule.protobuf.go and rule.protobuf.rust (PROTO-001, PROTO-002,
// PROTO-003): one job that runs protoc
// for all of a task's .proto files with the language's output options, and
// the plugins the language needs. Its command names protoc and the plugins
// by the placeholders of the rule's tool params (DSL-008), which the
// machine that runs the job substitutes.
#pragma once

#include "cxx/primitives.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::protobuf {

// protobuf.generate.
bool IsPrimitive(const std::string& kind);

// Its fields: language ("cpp", "go" or "rust"), protos, import_paths,
// dep_protos (the .proto files of the dependencies' proto artifacts, which
// it reads but generates no code for), grpc, protoc, plugin (the language's
// plugin, protoc-gen-go, protoc-gen-prost), grpc_plugin (grpc_cpp_plugin,
// protoc-gen-go-grpc, protoc-gen-tonic), and for Go module (the directory
// that holds go.mod, the task's recipe directory without it) and package
// (the Go package's directory, module or below it).
const std::vector<cxx::FieldDecl>& Fields();

struct FieldError {
    std::string field;
    std::string message;
};

// A job's fields checked where the task sets them: protos isn't empty,
// and each of them is below one of its import paths (PROTO-001); a Go
// package is the module or a directory below it (PROTO-002); and with
// grpc for C++ or Go, no .proto file of protos is a file a job produces
// (the task's or a dependency's), whose service declarations can't be read
// when the task is evaluated (PROTO-001 rule 4, PROTO-002 rule 2).
// names gives the name messages call a field by.
std::optional<FieldError> Check(const cxx::FieldValues& fields, const std::string& task, const std::string& task_dir,
                                const std::function<std::string(const std::string&)>& names = {});

// The command of a protobuf.generate job: protoc with -I for each import
// path, the language's output options and the plugins it runs, for each of
// protos. Its inputs are protos, dep_protos and the .proto files below the
// import paths that are workspace directories, which it may import; its
// outputs are the files protoc writes for protos (PROTO-001, PROTO-002):
// with grpc, the gRPC files only of the .proto files that declare a
// service, as their text (ctx.read_file) gives them; or for Rust the
// directory rust/, where prost writes a file per protobuf package
// (PROTO-003).
std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields, const cxx::Context& ctx);

// The names of the service declarations of a .proto file's text, in order:
// its top-level service <name> { declarations, without its comments and
// string literals.
std::vector<std::string> Services(const std::string& proto);

// Why a protobuf.generate job whose protoc exited with exit_code failed:
// protoc's messages, in which a .proto file it names by its path below an
// import path is named by its workspace path, as api/api.proto:3:13
// (PROTO-001 rule 5, ENGINE-006).
std::string Failure(const cxx::FieldValues& fields, int exit_code, const std::string& output);

// The path of a .proto file below the first of the import paths that holds
// it, as protoc names it, or nothing if none does. Paths are workspace
// paths, or a job's outputs when producer is set.
std::optional<std::string> VirtualPath(const dsl::Value& proto, const std::vector<dsl::Value>& import_paths);

}  // namespace jolt::protobuf
