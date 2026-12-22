#include <iostream>
#include <string>

#include "banner/banner.h"
#include "greet/greet.h"

int main(int argc, char** argv) {
    std::string name = argc > 1 ? argv[1] : "world";
#ifdef HELLO_DEBUG
    std::cerr << "hello: " << argc - 1 << " argument(s)\n";
#endif
    if (name == "--version") {
        std::cout << "hello (" << HELLO_VARIANT << "), with greet " << greet::Version() << ", built " << __DATE__ << "\n";
        return 0;
    }
#ifdef GREET_HAS_SHOUT
    if (name == "--shout") {
        std::cout << greet::Shout(argc > 2 ? argv[2] : "world") << "\n";
        return 0;
    }
#endif
    if (name == "--banner") {
        std::cout << banner::Frame(greet::Hello(argc > 2 ? argv[2] : "world")) << "\n";
        return 0;
    }
    std::cout << greet::Hello(name) << "\n";
    return 0;
}
