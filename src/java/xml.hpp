// A small XML reader for what the Java rules read (JAVA-002, JAVA-004):
// Maven POMs, maven-metadata.xml and the JUnit console launcher's reports.
// It keeps elements, their attributes and their text; comments,
// processing instructions and the document type are skipped, and the
// predefined and numeric character references are decoded. No namespaces
// are resolved: a name is kept as written.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::java::xml {

struct Element {
    std::string name;
    std::map<std::string, std::string> attributes;
    std::string text;  // the element's own text, its children's left out
    std::vector<std::unique_ptr<Element>> children;

    // The first child named name, or null.
    const Element* Child(std::string_view name) const;
    // Every child named name, in order.
    std::vector<const Element*> Children(std::string_view name) const;
    // The text of the child named name, trimmed; nothing without one.
    std::optional<std::string> ChildText(std::string_view name) const;
    // The text, trimmed.
    std::string Trimmed() const;
};

// The document's root element, or why it isn't well-formed XML, with the
// line.
std::variant<std::unique_ptr<Element>, std::string> Parse(std::string_view text);

// Text escaped for XML content and attribute values.
std::string Escape(std::string_view s);

}  // namespace jolt::java::xml
