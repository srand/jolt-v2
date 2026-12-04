#include <iostream>

#include "greet/greet.h"

int main(int argc, char** argv) {
    std::string name = argc > 1 ? argv[1] : "world";
    std::cout << greet::Hello(name) << "\n" << greet::Goodbye(name) << "\n";
#if defined(GREET_SHARED)
    std::cout << "(greet is a shared library)\n";
#endif
    return 0;
}
