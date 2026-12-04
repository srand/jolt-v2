#include <cctype>
#include <iostream>
#include <string>

int main() {
    std::string text = std::string(GREETING) + ", Jolt!";
#if defined(SHOUT)
    for (char& c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
#endif
    std::cout << text << "\n";
    return 0;
}
