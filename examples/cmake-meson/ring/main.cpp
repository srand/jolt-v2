#include <iostream>

#include "shapes/shapes.h"

int main() {
    std::cout << "ring: between the radii 2 and 3 the area is " << shapes::CircleArea(3) - shapes::CircleArea(2) << "\n";
    return 0;
}
