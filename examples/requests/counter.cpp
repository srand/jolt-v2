#include <iostream>

int main() {
    for (int i = 1; i <= 3; ++i) std::cout << i << (i < 3 ? " " : "\n");
    return 0;
}
