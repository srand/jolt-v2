#include "greeting/greeting.h"

#include "greeting.pb.h"

namespace greeting {

std::string Encode(const std::string& name, int times) {
    Greeting g;
    g.set_name(name);
    g.set_times(times);
    return g.SerializeAsString();
}

std::string Decode(const std::string& bytes) {
    Greeting g;
    if (!g.ParseFromString(bytes)) return "not a greeting";
    std::string out;
    for (int i = 0; i < g.times(); ++i) out += "Hello, " + g.name() + "!\n";
    return out;
}

}  // namespace greeting
