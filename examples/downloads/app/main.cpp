#include <zlib.h>

#include <iostream>
#include <nlohmann/json.hpp>
#include <string>

int main() {
    nlohmann::json doc = {{"tool", "jolt"}, {"zlib", zlibVersion()}, {"patch", ZLIB_PATCHED}};
    std::string text = doc.dump();
    uLongf size = compressBound(text.size());
    std::string packed(size, '\0');
    if (compress(reinterpret_cast<Bytef*>(packed.data()), &size, reinterpret_cast<const Bytef*>(text.data()), text.size()) != Z_OK) {
        return 1;
    }
    std::cout << text << "\n" << text.size() << " bytes, " << size << " compressed\n";
    return 0;
}
