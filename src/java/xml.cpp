#include "java/xml.hpp"

#include <cctype>
#include <format>

namespace jolt::java::xml {

namespace {

bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool nameChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':' || c == '-' || c == '.' || static_cast<unsigned char>(c) >= 0x80;
}

void appendUtf8(std::string& out, unsigned long cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

struct Fail {
    std::string message;
};

class Parser {
public:
    explicit Parser(std::string_view t) : t_(t) {}

    std::unique_ptr<Element> Document() {
        std::unique_ptr<Element> root;
        while (true) {
            skipSpace();
            if (k_ >= t_.size()) break;
            if (t_.substr(k_).starts_with("<?")) {
                skipPast("?>");
            } else if (t_.substr(k_).starts_with("<!--")) {
                skipPast("-->");
            } else if (t_.substr(k_).starts_with("<!")) {
                skipDoctype();
            } else if (t_[k_] == '<') {
                if (root) fail("there is more than one root element");
                root = element();
            } else {
                fail("there is text outside the root element");
            }
        }
        if (!root) fail("there is no root element");
        return root;
    }

private:
    std::string_view t_;
    std::size_t k_ = 0;

    int line() const {
        int n = 1;
        for (std::size_t i = 0; i < k_ && i < t_.size(); ++i) n += t_[i] == '\n';
        return n;
    }
    [[noreturn]] void fail(const std::string& why) const { throw Fail{std::format("line {}: {}", line(), why)}; }

    void skipSpace() {
        while (k_ < t_.size() && space(t_[k_])) ++k_;
    }
    void skipPast(std::string_view end) {
        auto at = t_.find(end, k_);
        if (at == std::string_view::npos) fail(std::format("\"{}\" is missing", end));
        k_ = at + end.size();
    }
    void skipDoctype() {
        // <!DOCTYPE ... [ ... ]>
        int depth = 0;
        for (; k_ < t_.size(); ++k_) {
            if (t_[k_] == '[') ++depth;
            else if (t_[k_] == ']') --depth;
            else if (t_[k_] == '>' && depth <= 0) {
                ++k_;
                return;
            }
        }
        fail("the document type isn't closed");
    }
    std::string name() {
        std::size_t s = k_;
        while (k_ < t_.size() && nameChar(t_[k_])) ++k_;
        if (k_ == s) fail("a name is expected");
        return std::string(t_.substr(s, k_ - s));
    }
    std::string decode(std::string_view raw) {
        std::string out;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != '&') {
                out += raw[i];
                continue;
            }
            auto semi = raw.find(';', i);
            if (semi == std::string_view::npos) fail("a character reference isn't closed");
            std::string_view ref = raw.substr(i + 1, semi - i - 1);
            if (ref == "lt") out += '<';
            else if (ref == "gt") out += '>';
            else if (ref == "amp") out += '&';
            else if (ref == "quot") out += '"';
            else if (ref == "apos") out += '\'';
            else if (ref.starts_with("#x") || ref.starts_with("#X")) appendUtf8(out, std::stoul(std::string(ref.substr(2)), nullptr, 16));
            else if (ref.starts_with("#")) appendUtf8(out, std::stoul(std::string(ref.substr(1))));
            else fail(std::format("the entity \"&{};\" isn't defined", ref));
            i = semi;
        }
        return out;
    }
    std::unique_ptr<Element> element() {
        auto e = std::make_unique<Element>();
        ++k_;  // <
        e->name = name();
        while (true) {
            skipSpace();
            if (k_ >= t_.size()) fail(std::format("the element <{}> isn't closed", e->name));
            if (t_[k_] == '/') {
                if (k_ + 1 >= t_.size() || t_[k_ + 1] != '>') fail("\"/>\" is expected");
                k_ += 2;
                return e;
            }
            if (t_[k_] == '>') {
                ++k_;
                break;
            }
            std::string a = name();
            skipSpace();
            if (k_ >= t_.size() || t_[k_] != '=') fail(std::format("the attribute {} has no value", a));
            ++k_;
            skipSpace();
            if (k_ >= t_.size() || (t_[k_] != '"' && t_[k_] != '\'')) fail(std::format("the value of {} isn't quoted", a));
            char q = t_[k_++];
            auto end = t_.find(q, k_);
            if (end == std::string_view::npos) fail(std::format("the value of {} isn't closed", a));
            e->attributes[a] = decode(t_.substr(k_, end - k_));
            k_ = end + 1;
        }
        // Content.
        while (true) {
            if (k_ >= t_.size()) fail(std::format("the element <{}> isn't closed", e->name));
            if (t_.substr(k_).starts_with("</")) {
                k_ += 2;
                std::string n = name();
                if (n != e->name) fail(std::format("</{}> closes <{}>", n, e->name));
                skipSpace();
                if (k_ >= t_.size() || t_[k_] != '>') fail("\">\" is expected");
                ++k_;
                return e;
            }
            if (t_.substr(k_).starts_with("<!--")) {
                skipPast("-->");
            } else if (t_.substr(k_).starts_with("<![CDATA[")) {
                auto end = t_.find("]]>", k_);
                if (end == std::string_view::npos) fail("a CDATA section isn't closed");
                e->text += t_.substr(k_ + 9, end - k_ - 9);
                k_ = end + 3;
            } else if (t_.substr(k_).starts_with("<?")) {
                skipPast("?>");
            } else if (t_[k_] == '<') {
                e->children.push_back(element());
            } else {
                auto end = t_.find('<', k_);
                if (end == std::string_view::npos) end = t_.size();
                e->text += decode(t_.substr(k_, end - k_));
                k_ = end;
            }
        }
    }
};

}  // namespace

const Element* Element::Child(std::string_view n) const {
    for (const auto& c : children) {
        if (c->name == n) return c.get();
    }
    return nullptr;
}

std::vector<const Element*> Element::Children(std::string_view n) const {
    std::vector<const Element*> out;
    for (const auto& c : children) {
        if (c->name == n) out.push_back(c.get());
    }
    return out;
}

std::string Element::Trimmed() const {
    std::size_t a = 0, b = text.size();
    while (a < b && space(text[a])) ++a;
    while (b > a && space(text[b - 1])) --b;
    return text.substr(a, b - a);
}

std::optional<std::string> Element::ChildText(std::string_view n) const {
    const Element* c = Child(n);
    if (!c) return std::nullopt;
    return c->Trimmed();
}

std::variant<std::unique_ptr<Element>, std::string> Parse(std::string_view text) {
    // A byte order mark.
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    try {
        return Parser(text).Document();
    } catch (const Fail& f) {
        return f.message;
    } catch (const std::exception&) {
        return std::string("a character reference isn't a number");
    }
}

std::string Escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\n': out += "&#10;"; break;
        case '\r': out += "&#13;"; break;
        case '\t': out += "&#9;"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) continue;
            out += c;
        }
    }
    return out;
}

}  // namespace jolt::java::xml
