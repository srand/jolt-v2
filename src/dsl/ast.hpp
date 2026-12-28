// The syntax tree of recipe files (DSL-001). It keeps comments, blank lines
// and the author's line breaks in lists and maps, which the formatter needs
// (DSL-017).
#pragma once

#include "dsl/lexer.hpp"
#include "dsl/source.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace jolt::dsl {

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

// A piece of a string or a name pattern: literal text, or a ${...} expression.
struct TemplatePart {
    std::string text;  // literal text, escapes resolved (empty for an expression)
    ExprPtr expr;      // the expression of a ${...}, or null
};

// What surrounds an element of a multi-line list or map, or a statement.
struct Trivia {
    std::vector<Comment> comments;  // on lines of their own, before it
    bool blank_before = false;      // a blank line before it (or its first comment)
    bool blank_after_comments = false;  // a blank line between its comments and it
    std::optional<Comment> trailing;
};

// key = value in a map or a binding.
struct Entry {
    std::string key;      // a string key with its escapes decoded (DSL-001)
    std::string raw_key;  // a string key as written between the quotes
    bool key_is_string = false;
    ExprPtr value;
    Pos pos;
    Trivia trivia;
};

struct Expr {
    enum class Kind {
        integer,        // text: digits
        quantity,       // text: digits, unit: B, KiB, ..., s, min, h, as written
        string,         // raw: as written between the quotes; parts
        boolean,        // text: "true" or "false"
        none_,          // the literal none (DSL-033); text: "none"
        name,           // text: as written; parts if it is a pattern such as ${name}
        member,         // args[0].text
        call,           // args[0](args[1...])
        binding,        // args[0] { entries }: a task with bound parameters
        at_config,      // args[0]@text: firmware@cortex-m4-gcc, protoc@exec (DSL-007)
        private_,       // private args[0]
        task_ref,       // task args[0]: a tool param's value, as task protoc@exec (DSL-008)
        not_,           // !args[0]
        binary,         // args[0] op args[1]; op_pos is where op is
        conditional,    // args[0] ? args[1] : args[2]
        list,           // [args...]
        comprehension,  // [for text in args[0] if args[1]: args[2]]; args[1] may be null
        map,            // { entries }
        index,          // args[0][args[1]] (DSL-003)
        map_comprehension,  // {for text in args[0] if args[1]: args[2] = args[3]}; args[1] may be null
        paren,          // (args[0])
        // A job's run as Python (DSL-025): python [args[0]...], whose
        // args[0] is the list of the script and its arguments, and
        // python { raw }, whose raw is the code between the braces as
        // written and op_pos where its "{" is.
        python_script,
        python_code,
    };
    Kind kind;
    Pos pos;
    std::string text;
    std::string unit;
    std::string raw;
    std::string op;
    Pos op_pos;                       // binary: the position of the operator, which errors of "/" name (DSL-002)
    std::vector<TemplatePart> parts;
    std::vector<ExprPtr> args;
    std::vector<Entry> entries;
    std::vector<Trivia> item_trivia;  // for a multi-line list: one per element in args
    bool multiline = false;           // a list or map with a line break after its "[" or "{"
    Trivia closing;                   // comments before the closing "]" or "}" of a multi-line one
};

// A name of an enum type as written (DSL-041): an identifier, or what
// evaluation reports as not being one, a string ("c++17") or a dotted name
// (tar.gz).
struct EnumName {
    std::string text;
    Pos pos;
    bool quoted = false;
};

// A type in a param declaration: bool, list<path>, map<string, int>, path?,
// enum { a, b }.
struct Type {
    std::string name;
    std::vector<Type> args;
    Pos pos;
    bool optional = false;  // T? (DSL-033)
    bool is_enum = false;   // enum { names } (DSL-041); name is "enum"
    std::vector<EnumName> names{};
};

struct Stmt;

struct Body {
    std::vector<Stmt> stmts;
    Pos open;
    Pos close;
    bool one_line = false;  // written as { statement } on one line
    std::optional<Comment> open_trailing;  // a comment after the "{" on its line
    Trivia closing;         // comments before the closing "}"
};

struct SwitchCase {
    std::vector<ExprPtr> values;  // empty for default
    bool is_default = false;
    Pos pos;
    Body body;
    Trivia trivia;
};

// The range of an int param, in <min>..<max> (DSL-043): its bounds as
// written, each a run of digits; one of them may be left out, not both.
struct ParamRange {
    std::optional<std::string> min, max;
    Pos pos;               // where the range starts
    Pos min_pos, max_pos;  // of each bound that is written

    // As jolt fmt writes it: 1..64, 1.. or ..9.
    std::string Text() const { return min.value_or("") + ".." + max.value_or(""); }
};

struct Stmt {
    enum class Kind {
        assign,    // target op value
        block,     // keyword label { body }: task, rule, config, job, export, file, ...
        param,     // param name: type [from address] [in allowed | in range] [= value] [per_file]
        use,       // use target [{ body }]
        tool,      // tool name = task value
        provides,  // provides name op value
        for_each,  // for each name in value { body }
        switch_,   // switch value { cases }
        host,      // host name [{ body }]
        inherit,   // inherit none | inherit [names], in a use block (DSL-008)
        let_,      // let name[: type] = value, a local (DSL-029)
    };
    Kind kind;
    Pos pos;
    Trivia trivia;
    std::vector<std::string> target;  // assign: the dotted name; use: rule.cxx.library as parts
    std::string op;                   // "=" or "+=", for assign and provides
    std::string keyword;              // block
    ExprPtr label;                    // block: a name, a dotted name pattern or a string; may be null
    ExprPtr base;                     // task, toolchain or config <name> : <base> { ... } (DSL-019, DSL-023, DSL-035); may be null
    std::string result;               // use: the symbol of "sym = use rule.x", empty if none (DSL-008)
    std::optional<std::vector<std::string>> names;  // inherit: the uses to inherit from; none means "inherit none"
    std::string name;                 // param, tool, provides, for_each, host, let; override: the kind it amends, as task (DSL-028)
    Type type;                        // param, let; a typed field in a rule's export block (name empty if none)
    std::optional<std::string> address;  // param: from <address>, its task-scope address in a rule (DSL-008)
    ExprPtr allowed;                  // param
    std::optional<ParamRange> range;       // param: in <min>..<max>, in place of allowed (DSL-043)
    ExprPtr value;                    // assign, param default, tool, provides, for_each, switch subject, let
    bool abstract_ = false;           // abstract task <name> { ... } (DSL-019)
    bool final_ = false;              // use final preset.<name> (DSL-020)
    bool per_file = false;            // param
    bool session = false;             // export <name> session { ... }: a session artifact (ENGINE-016)
    std::optional<Body> body;         // block, use, for_each, host
    std::vector<SwitchCase> cases;    // switch
};

struct File {
    std::string path;
    FileKind kind = FileKind::build;
    std::vector<Stmt> stmts;
    Trivia closing;  // comments at the end of the file
    // Comments in places the tree has no room for, such as between the parts
    // of a statement that spans lines.
    std::vector<Comment> stray;
};

// A compact rendering of a tree, for tests: (task app (= sources (list "main.cpp"))).
std::string Dump(const File& f);
std::string Dump(const Expr& e);

// The name an expression is, a.b.c of its parts; "" if it is anything else.
std::string DottedName(const Expr& e);

}  // namespace jolt::dsl
