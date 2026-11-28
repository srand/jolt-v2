#include <greeting/greeting.h>

#include <cstdio>

int main(int argc, char** argv) {
    std::string bytes = greeting::Encode(argc > 1 ? argv[1] : "protobuf", 2);
    std::printf("%zu bytes on the wire\n%s", bytes.size(), greeting::Decode(bytes).c_str());
    return 0;
}
