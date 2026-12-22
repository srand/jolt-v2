#include <iostream>
#include <string>

#include "greet/greet.h"

int main(int argc, char** argv) {
    std::string name = argc > 1 ? argv[1] : "world";
    if (name == "--version") {
        std::cout << "hello, with greet " << greet::Version() << "\n";
        return 0;
    }
    std::cout << greet::Hello(name) << "\n";
    return 0;
}
