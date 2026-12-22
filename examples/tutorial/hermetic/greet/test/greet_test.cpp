#include <iostream>

#include "greet/greet.h"

// Returns 1 and says what differs when got isn't want.
static int Check(const std::string& got, const std::string& want) {
    if (got == want) return 0;
    std::cerr << "got \"" << got << "\", want \"" << want << "\"\n";
    return 1;
}

int main() {
    int failures = 0;
    failures += Check(greet::Hello("world"), "Hello, world!");
    failures += Check(greet::Hello(""), "Hello, !");
    failures += Check(greet::Shout("world"), "HELLO, WORLD!!!");
    std::cout << (failures == 0 ? "greet: all tests passed" : "greet: tests failed") << "\n";
    return failures == 0 ? 0 : 1;
}
