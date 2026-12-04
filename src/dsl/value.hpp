// Values and types of the recipe language (DSL-002).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dsl {

// string, bool, int, size, duration, path, list<T> and map<string, T>.
// There is no null. tool is the type of a rule's params whose value is a
// program for its jobs' commands (DSL-008), and of nothing else.
struct ValueType {
    enum class Kind { string, boolean, integer, size, duration, path, list, map, tool };
    Kind kind = Kind::string;
    std::shared_ptr<const ValueType> elem;  // for list and map

    static ValueType Of(Kind k) { return ValueType{k, nullptr}; }
    static ValueType ListOf(ValueType e) { return ValueType{Kind::list, std::make_shared<ValueType>(std::move(e))}; }
    static ValueType MapOf(ValueType e) { return ValueType{Kind::map, std::make_shared<ValueType>(std::move(e))}; }

    // As written in recipes: list<path>, map<string, int>.
    std::string String() const;
};

// A piece of a string. A string can hold placeholders for machine-specific
// values, such as ${out} or a tool's executable, which stay symbolic until
// the machine that runs the job substitutes them (DSL-008), and paths, which
// are staged inputs.
struct Segment {
    enum class Kind { text, placeholder, path };
    Segment() = default;
    Segment(Kind k, std::string t, std::string p = {}) : kind(k), text(std::move(t)), producer(std::move(p)) {}
    Kind kind = Kind::text;
    std::string text;  // the text, the placeholder's name, or the workspace path
    std::string producer;  // for the path of a generated file: the job that generates it

    bool operator==(const Segment&) const = default;
};

struct Value {
    // tool: a program for a rule's tool param (DSL-008), host.<name> or
    // task <task>[@<config>]: text is the host program's or the task's
    // name, b is true for a host program, and producer holds the task's
    // configuration, "exec" for @exec, or "" for none.
    enum class Kind { string, boolean, integer, size, duration, path, list, map, placeholder, tool };
    Kind kind = Kind::string;
    std::vector<Segment> segments;  // string: plain text is one text segment (or none, for "")
    std::string text;               // path: the workspace path; placeholder: its name
    // For a path to a file that a job generates: the job (as named by the
    // evaluation that declared it), and text is relative to its ${out}.
    std::string producer;
    bool b = false;
    std::int64_t i = 0;             // integer; size in bytes; duration in seconds
    std::vector<Value> items;       // list
    std::vector<std::pair<std::string, Value>> entries;  // map, in the order written

    static Value String(std::string s);
    static Value Bool(bool b);
    static Value Int(std::int64_t i);
    static Value Size(std::int64_t bytes);
    static Value Duration(std::int64_t seconds);
    static Value Path(std::string workspace_path);
    static Value Generated(std::string producer, std::string relative);
    static Value List(std::vector<Value> items);
    static Value Map(std::vector<std::pair<std::string, Value>> entries);
    static Value Placeholder(std::string name);
    static Value HostTool(std::string host);
    static Value TaskTool(std::string task, std::string config);

    // A string without placeholders or paths.
    bool IsPlainString() const;
    // The text of a plain string.
    std::string Plain() const;

    // The value's type, for error messages: list<path>; an empty list is "list".
    std::string TypeName() const;

    // A compact rendering, for tests and messages: "a", 12, ["x", "y"], path:lib/a.cpp.
    std::string String() const;

    bool operator==(const Value& o) const;
};

}  // namespace jolt::dsl
