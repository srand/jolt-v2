#include <zlib.h>

#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

int main() {
    const std::string text = nlohmann::json{{"zlib", zlibVersion()}, {"zeros", std::vector<int>(100)}}.dump();
    uLongf size = compressBound(text.size());
    std::vector<Bytef> packed(size);
    if (compress(packed.data(), &size, reinterpret_cast<const Bytef*>(text.data()), text.size()) != Z_OK) return 1;
    std::cout << "zlib " << zlibVersion() << ": " << text.size() << " bytes of JSON, " << size << " compressed\n";
    return 0;
}
