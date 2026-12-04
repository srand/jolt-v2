// What the code generation primitives protobuf.generate (PROTO-001,
// PROTO-002, PROTO-003) and flatbuffers.generate (FLATBUF-001) share: their
// fields' access, the arguments of their commands, their include
// directories, the .proto or .fbs files they may read, and the Go package
// their Go is generated into.
#pragma once

#include "cxx/primitives.hpp"

#include <string>
#include <variant>
#include <vector>

namespace jolt::codegen {

cxx::FieldDecl Field(std::string name, dsl::ValueType type, bool required = false, std::vector<std::string> allowed = {});

const dsl::Value* Get(const cxx::FieldValues& f, const std::string& name);
std::vector<dsl::Value> GetList(const cxx::FieldValues& f, const std::string& name);
bool GetBool(const cxx::FieldValues& f, const std::string& name);

// An argument of plain text.
dsl::Value Text(std::string s);
// prefix followed by a path, as -I<dir>.
dsl::Value WithPath(std::string prefix, const dsl::Value& p);
// prefix followed by a program's placeholder, as --plugin=protoc-gen-go=${...}.
dsl::Value WithProgram(std::string prefix, const dsl::Value& program);
// prefix followed by ${out} and, unless empty, /dir.
dsl::Value WithOut(std::string prefix, const std::string& dir);

// A path without its trailing "/": a directory output names its directory.
std::string DirText(const dsl::Value& p);

// The directories a job searches for the files its sources include or
// import: those of the field dirs, else the directories of the files of
// the field files, each once.
std::vector<dsl::Value> IncludeDirs(const cxx::FieldValues& f, const std::string& dirs, const std::string& files);

// The inputs of a job that reads sources and the files they include: files,
// then dep_files, then the files with the extension ext below each of
// dirs that is a workspace directory and that are in the task's directory
// (ctx.task_dir), and each generated directory as a whole, each once,
// after those already in inputs. A directory outside the task's reaches
// only the files of dep_files (PROTO-001 rule 3, FLATBUF-001 rule 3).
void AddInputs(std::vector<dsl::Value>& inputs, const std::vector<dsl::Value>& files, const std::vector<dsl::Value>& dep_files,
               const std::vector<dsl::Value>& dirs, const std::string& ext, const cxx::Context& ctx);

// The Go package's directory below the module: the field package relative
// to the field module, the directory that holds go.mod (PROTO-002), or
// without it to the task's recipe directory, which holds go.mod by default
// (GO-001); or an error, for a package that isn't the module or below it.
// kind names the job kind in its errors.
std::variant<std::string, std::string> GoPackage(const cxx::FieldValues& f, const std::string& task_dir, const std::string& kind);

// The words of a .proto file's or a schema's text, in order, without its
// comments (// and /* */) and string literals (in double or single
// quotes); a string literal is the empty word, and any other character
// that isn't white space, such as ".", ";" or "{", is a word of its own, so
// that a dotted name is its parts and dots.
std::vector<std::string> Words(const std::string& text);

// Whether c may start an identifier.
bool IdentStart(char c);

}  // namespace jolt::codegen
