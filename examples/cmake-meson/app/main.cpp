#include <iostream>

#include "colors/colors.h"
#include "shapes/shapes.h"

int main() {
    std::cout << colors::Green("area of a circle of radius 2: ") << shapes::CircleArea(2) << "\n";
    return 0;
}
