#include <iostream>

#include "text/text.h"

int main() {
    const bool ok = text::Upper("Hello, world!") == "HELLO, WORLD!" && text::Upper("") == "";
    std::cout << (ok ? "text: all tests passed" : "text: tests failed") << "\n";
    return ok ? 0 : 1;
}
