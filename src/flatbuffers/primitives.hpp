// The primitive flatbuffers.generate of the builtin rules
// rule.flatbuffers.cxx, rule.flatbuffers.go and rule.flatbuffers.rust
// (FLATBUF-001): one job that runs flatc for all of a task's .fbs schemas
// with the language's option. Its command names flatc by the placeholder of
// the rule's tool param (DSL-008), which the machine that runs the job
// substitutes.
#pragma once

#include "cxx/primitives.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::flatbuffers {

// flatbuffers.generate.
bool IsPrimitive(const std::string& kind);

// Its fields: language ("cpp", "go" or "rust"), schemas, include_paths,
// dep_schemas (the .fbs files of the dependencies' flatbuffers artifacts,
// which it reads but generates no code for), grpc, flags, flatc, and for
// Go package and module (the directory that holds go.mod, PROTO-002).
const std::vector<cxx::FieldDecl>& Fields();

struct FieldError {
    std::string field;
    std::string message;
};

// A job's fields checked where the task sets them: schemas isn't empty; a
// Go package is a directory below the task's recipe directory; with grpc
// for C++ or Go, no schema is a file a job produces (the task's or a
// dependency's), whose rpc_service declarations can't be read when the task
// is evaluated; and with grpc for Go, each schema that declares an
// rpc_service, as read_file gives its text, has a namespace whose last
// element is the name of the Go package: that of --go-namespace in flags,
// else the last element of package (FLATBUF-001 rules 2, 6, 8). names
// gives the name messages call a field by.
std::optional<FieldError> Check(const cxx::FieldValues& fields, const std::string& task, const std::string& task_dir,
                                const std::function<std::string(const std::string&)>& names = {},
                                const std::function<std::optional<std::string>(const std::string&)>& read_file = {});

// The command of a flatbuffers.generate job: flatc with the language's
// option, --grpc with grpc, -o, -I for each include path and the flags, for
// all of schemas. Its inputs are schemas, dep_schemas and the .fbs files
// below the include paths that are workspace directories, which they may
// include. Its outputs are the files flatc writes for schemas: for C++
// <name>_generated.h in cpp/ (and with grpc <name>.grpc.fb.cc and
// <name>.grpc.fb.h for a schema that declares an rpc_service), for Go
// <name>_generated.go in the package (and with grpc <service>_grpc.go for
// each rpc_service), and for Rust the directory rust/ (FLATBUF-001 rules 3,
// 4). The services are read from the schemas' text (ctx.read_file).
std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields, const cxx::Context& ctx);

// Why a flatbuffers.generate job whose flatc exited with exit_code failed:
// flatc's messages, in which a schema it names by its absolute path below
// the workspace root is named by its workspace path, as
// msg/monster.fbs:3: 9: error: ... (FLATBUF-001 rule 6, ENGINE-006).
std::string Failure(const cxx::FieldValues& fields, int exit_code, const std::string& output, const std::string& root);

// The names of the rpc_service declarations of a schema's text, in order,
// without its comments and string literals.
std::vector<std::string> Services(const std::string& schema);

// The namespace a schema's text declares, as game.data: that of its last
// namespace declaration, without its comments and string literals; nothing
// if it declares none.
std::optional<std::string> Namespace(const std::string& schema);

}  // namespace jolt::flatbuffers
