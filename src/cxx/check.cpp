#include "cxx/check.hpp"

#include <format>

namespace jolt::cxx {

namespace {

// The marks around an int in a value check's object, and the two words of
// an order check's, as a big-endian and a little-endian target store them.
constexpr std::string_view valueOpen = "JOLT-CHECK-VALUE[";
constexpr int valueDigits = 18;
constexpr std::string_view orderBig = "JOLTENDI";
constexpr std::string_view orderLittle = "TLOJIDNE";

// char jolt_check_value[] = "JOLT-CHECK-VALUE[<18 digits of expr>]", each
// digit a constant expression, so that the compiler writes the value's
// digits into the object's data. It has external linkage and isn't const,
// so that C++ emits it though nothing reads it.
std::string valueArray(const std::string& expr) {
    std::string out = std::format("#define JOLT_CHECK_VALUE ((unsigned long long)({}))\nchar jolt_check_value[] = {{", expr);
    for (char ch : valueOpen) out += std::format("'{}', ", ch);
    std::string divisor = "1";
    for (int k = 1; k < valueDigits; ++k) divisor += '0';
    for (int k = 0; k < valueDigits; ++k) {
        out += std::format("(char)('0' + (JOLT_CHECK_VALUE / {}ULL) % 10), ", divisor);
        divisor.pop_back();
        if (divisor.empty()) divisor = "1";
    }
    return out + "']', 0};\n";
}

const char* mainOpen = "int main(void) {\n";

}  // namespace

std::string CheckPreamble(const Check& c) {
    std::string out;
    for (const auto& h : c.includes) out += std::format("#include <{}>\n", h);
    out += c.prefix;
    if (!c.prefix.empty() && c.prefix.back() != '\n') out += '\n';
    return out;
}

CheckPlan PlanCheck(const Check& c, std::string_view kind) {
    CheckPlan p;
    const std::string pre = CheckPreamble(c);
    auto arg = [&](std::size_t k) -> const std::string& {
        static const std::string none;
        return k < c.args.size() ? c.args[k] : none;
    };
    const std::string& f = c.function;
    if (f == "has_header" || f == "check_header") {
        p.step = f == "has_header" ? CheckStep::preprocess : CheckStep::compile;
        p.source = pre + std::format("#include <{}>\n", arg(0));
    } else if (f == "has_header_symbol") {
        // A macro counts; anything else must be something an expression
        // can name: a function, a variable or an enumerator.
        p.source = pre + std::format("#include <{0}>\n{2}#ifndef {1}\n  (void){1};\n#endif\n  return 0;\n}}\n", arg(0), arg(1), mainOpen);
    } else if (f == "has_function") {
        p.step = CheckStep::link;
        if (pre.empty()) {
            // Declared here, as a configure script declares it, so that the
            // answer says whether the libraries have it.
            p.source = std::format("#ifdef __cplusplus\nextern \"C\"\n#endif\nchar {0}(void);\n{1}  char (*volatile f)(void) = {0};\n  return f != 0 ? 0 : 1;\n}}\n",
                                   arg(0), mainOpen);
        } else {
            p.source = pre + std::format("{1}  void *volatile f = (void *)&{0};\n  return f != 0 ? 0 : 1;\n}}\n", arg(0), mainOpen);
        }
    } else if (f == "has_type") {
        p.source = pre + std::format("void jolt_check(void) {{ (void)sizeof({}); }}\n", arg(0));
    } else if (f == "has_member") {
        p.source = pre + std::format("void jolt_check(void) {{ (void)sizeof((({} *)0)->{}); }}\n", arg(0), arg(1));
    } else if (f == "sizeof") {
        p.answer = CheckAnswer::value;
        p.source = pre + valueArray(std::format("sizeof({})", arg(0)));
    } else if (f == "alignment") {
        // The offset of a member of the type that follows a char.
        p.answer = CheckAnswer::value;
        p.source = pre + std::format("#include <stddef.h>\nstruct jolt_check_align {{ char c; {} x; }};\n", arg(0)) +
                   valueArray("offsetof(struct jolt_check_align, x)");
    } else if (f == "endian") {
        p.answer = CheckAnswer::order;
        p.source = pre + "unsigned int jolt_check_order[] = {0x4a4f4c54u, 0x454e4449u};\n";
    } else if (f == "compiles" || f == "links") {
        if (f == "links") p.step = CheckStep::link;
        p.source = pre + arg(0);
        if (!p.source.empty() && p.source.back() != '\n') p.source += '\n';
    } else if (f == "has_argument") {
        p.strict_compile = true;
        p.flag = arg(0);
        // gcc accepts every -Wno-<x> until another diagnostic appears: the
        // warning itself is what it knows or doesn't.
        if (kind == "gcc" && p.flag.starts_with("-Wno-") && !p.flag.starts_with("-Wno-error")) p.flag = "-W" + p.flag.substr(5);
        p.source = pre + std::string(mainOpen) + "  return 0;\n}\n";
    } else if (f == "has_link_argument") {
        p.step = CheckStep::link;
        p.strict_link = true;
        p.flag = arg(0);
        p.source = pre + std::string(mainOpen) + "  return 0;\n}\n";
    } else if (f == "has_library") {
        p.step = CheckStep::link;
        p.library = arg(0);
        p.source = pre + std::string(mainOpen) + "  return 0;\n}\n";
    }
    return p;
}

CheckOutcome CheckAnswerOf(const Check& c, std::string_view kind, int exit_code, std::string_view output, const std::optional<std::string>& object) {
    auto failed = [](std::string why) { return CheckOutcome{{}, std::move(why)}; };
    auto answer = [](std::string a) { return CheckOutcome{std::move(a), {}}; };
    // A compiler that was killed, or that failed inside, gave no answer: a
    // compile that ran out of memory isn't a header that doesn't exist.
    if (exit_code >= 128) return failed(std::format("its command was killed by signal {}", exit_code - 128));
    for (std::string_view mark : {"internal compiler error", "terminated program", "PLEASE submit a bug report", "fatal error C1001"}) {
        if (output.find(mark) != std::string_view::npos) return failed(std::format("the compiler failed inside: its output has \"{}\"", mark));
    }
    const CheckPlan p = PlanCheck(c, kind);
    bool ok = exit_code == 0;
    // cl.exe only warns of an option it doesn't know (D9002), and so may
    // clang-cl.
    if (ok && p.strict_compile && kind == "msvc" &&
        (output.find("D9002") != std::string_view::npos || output.find("unknown argument") != std::string_view::npos)) {
        ok = false;
    }
    switch (p.answer) {
    case CheckAnswer::accepted: break;
    case CheckAnswer::value: {
        if (!ok) return answer("-1");
        auto v = object ? CheckValueIn(*object) : std::nullopt;
        if (!v) return failed("its object doesn't hold the value it was compiled to hold");
        return answer(std::to_string(*v));
    }
    case CheckAnswer::order: {
        if (!ok) return failed("the source that holds the byte order didn't compile");
        auto o = object ? CheckOrderIn(*object) : std::nullopt;
        if (!o) return failed("the target's byte order is neither little nor big");
        return answer(*o);
    }
    }
    return answer(ok ? "true" : "false");
}

std::optional<std::int64_t> CheckValueIn(std::string_view object) {
    for (std::size_t at = object.find(valueOpen); at != std::string_view::npos; at = object.find(valueOpen, at + 1)) {
        const std::size_t digits = at + valueOpen.size();
        if (digits + valueDigits + 1 > object.size() || object[digits + valueDigits] != ']') continue;
        std::int64_t v = 0;
        bool ok = true;
        for (int k = 0; k < valueDigits && ok; ++k) {
            const char ch = object[digits + static_cast<std::size_t>(k)];
            ok = ch >= '0' && ch <= '9';
            v = v * 10 + (ch - '0');
        }
        if (ok) return v;
    }
    return std::nullopt;
}

std::optional<std::string> CheckOrderIn(std::string_view object) {
    const bool big = object.find(orderBig) != std::string_view::npos;
    const bool little = object.find(orderLittle) != std::string_view::npos;
    if (big == little) return std::nullopt;
    return std::string(big ? "big" : "little");
}

}  // namespace jolt::cxx
