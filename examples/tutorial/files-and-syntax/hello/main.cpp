#include <iostream>

#include "greet/greet.h"

int main(int argc, char** argv) {
    std::cout << greet::Hello(argc > 1 ? argv[1] : "world") << "\n";
    return 0;
}
